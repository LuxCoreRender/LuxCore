/***************************************************************************
 * Copyright 1998-2026 by authors (see AUTHORS.txt)                        *
 *                                                                         *
 *   This file is part of LuxCoreRender.                                   *
 *                                                                         *
 * Licensed under the Apache License, Version 2.0 (the "License");         *
 * you may not use this file except in compliance with the License.        *
 * You may obtain a copy of the License at                                 *
 *                                                                         *
 *     http://www.apache.org/licenses/LICENSE-2.0                          *
 *                                                                         *
 * Unless required by applicable law or agreed to in writing, software     *
 * distributed under the License is distributed on an "AS IS" BASIS,       *
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.*
 * See the License for the specific language governing permissions and     *
 * limitations under the License.                                          *
 ***************************************************************************/

#include <unordered_map>

#include <boost/format.hpp>
#include <oneapi/tbb.h>

#include "luxrays/core/exttrianglemesh.h"
#include "luxrays/core/shape.h"
#include "slg/shape_modifiers/displacement.h"
#include "slg/usings.h"
#include "luxrays/utils/strutils.h"
#include "luxrays/core/trianglemesh.h"
#include "slg/scene/scene.h"

using namespace luxrays;
using namespace slg;


namespace {

// The minimum number of triangles for a chunk to be worth the temporary memory
// it requires
constexpr u_int MIN_TRIS_PER_CHUNK = 1024;

// The triangle index of the vertices not referenced by any triangle
constexpr u_int NO_TRIANGLE = 0xffffffffu;

// Returns, for each vertex, the index of the lowest-indexed triangle
// referencing it, or 0 if the vertex is not referenced by any triangle.
//
// The triangle array is partitioned in chunks and every chunk records, in its
// own private array, the minimum index of the triangles referencing a vertex.
// The chunk results are then combined with a per-vertex minimum. As every
// write targets a chunk-private array, no lock or atomic operation is
// required, and the result is deterministic: the minimum always wins, exactly
// like a serial first-wins pass over the triangles.
std::vector<u_int> ComputeVertexTriangleIndex(const ExtTriangleMesh &mesh) {
	const u_int vertCount = mesh.GetTotalVertexCount();
	const u_int triCount = mesh.GetTotalTriangleCount();
	const auto tris = mesh.GetTriangles();

	// One chunk per worker thread, without however splitting small meshes more
	// than necessary and without exceeding a small amount of temporary memory
	// (chunkCount * vertCount * sizeof(u_int) bytes): the chunk arrays must
	// stay cache friendly or the scatter pass below becomes memory bound and
	// slower than with less chunks
	const u_int maxChunksByMem = Max(2u,
			(u_int)(std::size_t(16) * 1024 * 1024 / (std::size_t(vertCount) * sizeof(u_int) + 1)));
	const u_int chunkCount = Max(1u, Min(triCount / MIN_TRIS_PER_CHUNK,
			Min((u_int)tbb::this_task_arena::max_concurrency(), maxChunksByMem)));
	const u_int trisPerChunk = (triCount + chunkCount - 1) / chunkCount;

	// The minimum triangle index referencing each vertex, per chunk. The chunk
	// arrays are disjoint so the writes are race free
	std::vector<u_int> chunkMins(std::size_t(chunkCount) * vertCount, NO_TRIANGLE);
	tbb::parallel_for(0u, chunkCount, [&](u_int chunkIndex) {
		u_int *mins = &chunkMins[std::size_t(chunkIndex) * vertCount];

		const u_int startTri = chunkIndex * trisPerChunk;
		const u_int endTri = Min(startTri + trisPerChunk, triCount);
		for (u_int triIndex = startTri; triIndex < endTri; ++triIndex) {
			const Triangle &tri = tris[triIndex];
			for (u_int j = 0; j < 3; ++j)
				mins[tri.v[j]] = Min(mins[tri.v[j]], triIndex);
		}
	});

	// Combine the chunk results: the lowest-indexed triangle referencing each
	// vertex wins
	std::vector<u_int> triangleIndex(vertCount, 0);
	tbb::parallel_for(0u, vertCount, [&](u_int vertIndex) {
		u_int triIndex = NO_TRIANGLE;
		for (u_int chunkIndex = 0; chunkIndex < chunkCount; ++chunkIndex)
			triIndex = Min(triIndex,
					chunkMins[std::size_t(chunkIndex) * vertCount + vertIndex]);
		triangleIndex[vertIndex] = (triIndex == NO_TRIANGLE) ? 0u : triIndex;
	});

	return triangleIndex;
}

// Computes the geometry differentials of each vertex from the triangle
// referencing it with the lowest index (see ComputeVertexTriangleIndex). The
// vertices not referenced by any triangle get zeroed differentials.
//
// The differential buffers are passed uninitialized: this function writes all
// their entries.
void ComputeVertexDifferentials(const ExtTriangleMesh &mesh,
		const std::vector<u_int> &triangleIndex,
		std::span<Vector> dpdu, std::span<Vector> dpdv,
		std::span<Normal> dndu, std::span<Normal> dndv) {
	if (mesh.GetTotalTriangleCount() == 0)
		return;

	const u_int vertCount = (u_int)triangleIndex.size();
	const auto tris = mesh.GetTriangles();

	tbb::parallel_for(0u, vertCount, [&](u_int vertIndex) {
		const u_int triIndex = triangleIndex[vertIndex];
		const Triangle &tri = tris[triIndex];

		// A vertex is always a corner of its associated triangle. If it is
		// not, the vertex is not referenced by any triangle (index 0): it gets
		// zeroed differentials
		if (tri.v[0] != vertIndex && tri.v[1] != vertIndex && tri.v[2] != vertIndex) {
			dpdu[vertIndex] = Vector(0.f, 0.f, 0.f);
			dpdv[vertIndex] = Vector(0.f, 0.f, 0.f);
			dndu[vertIndex] = Normal(0.f, 0.f, 0.f);
			dndv[vertIndex] = Normal(0.f, 0.f, 0.f);
			return;
		}

		const Normal shadeN = mesh.GetShadeNormal(Transform::TRANS_IDENTITY, vertIndex);
		mesh.GetDifferentials(Transform::TRANS_IDENTITY, triIndex, shadeN, 0,
				&dpdu[vertIndex], &dpdv[vertIndex],
				&dndu[vertIndex], &dndv[vertIndex]);
	});
}


// Compute the displaced positions of a mesh (height/vector displacement).
// Runs once per shape: the result is shared by all the submeshes of the
// result shape (a Buffer copy shares storage).
VertexBuffer ComputeDisplacedVertices(
		luxrays::ExtTriangleMeshRef srcMesh,
		const Texture &dispMap,
		const DisplacementShape::Params &params
) {
	const u_int vertCount = srcMesh.GetTotalVertexCount();
	const auto vertices = srcMesh.GetVertices();
	VertexBuffer newVertices(vertCount);

	// I need to build the dpdu, dpdv, dndu, dndv for each vertex. They are mostly
	// used for vector displacement but they may be used by the texture too.
	// They are allocated uninitialized: ComputeVertexDifferentials writes all
	// the entries, the ones of the vertices not referenced by any triangle
	// included
	const std::unique_ptr<Vector[]> dpduStorage(new Vector[vertCount]);
	const std::unique_ptr<Vector[]> dpdvStorage(new Vector[vertCount]);
	const std::unique_ptr<Normal[]> dnduStorage(new Normal[vertCount]);
	const std::unique_ptr<Normal[]> dndvStorage(new Normal[vertCount]);
	const std::span<Vector> dpdu(dpduStorage.get(), vertCount);
	const std::span<Vector> dpdv(dpdvStorage.get(), vertCount);
	const std::span<Normal> dndu(dnduStorage.get(), vertCount);
	const std::span<Normal> dndv(dndvStorage.get(), vertCount);

	// The lowest-indexed triangle referencing each vertex. Unreferenced
	// vertices get index 0.
	const std::vector<u_int> triangleIndex = ComputeVertexTriangleIndex(srcMesh);

	// Compute the geometry differentials of the vertices
	ComputeVertexDifferentials(srcMesh, triangleIndex, dpdu, dpdv, dndu, dndv);

	const auto tris(srcMesh.GetTriangles());

	const u_int binormalIndex = params.mapChannels[0];
	const u_int tangentIndex = params.mapChannels[1];
	const u_int normalIndex = params.mapChannels[2];

	tbb::parallel_for(0u, vertCount, [&](u_int i) {
		HitPoint hitPoint;
		
		hitPoint.fixedDir = Vector(0.f, 0.f, 1.f);
		hitPoint.p = srcMesh.GetVertex(Transform::TRANS_IDENTITY, i);

		hitPoint.geometryN = srcMesh.GetShadeNormal(Transform::TRANS_IDENTITY, i);
		hitPoint.interpolatedN = hitPoint.geometryN;
		hitPoint.shadeN = hitPoint.interpolatedN;

		hitPoint.defaultUV = srcMesh.HasUVs(params.uvIndex) ? srcMesh.GetUV(i, params.uvIndex) : UV(0.f, 0.f);
		hitPoint.mesh = &srcMesh;
		hitPoint.triangleIndex = triangleIndex[i];
		if (i == tris[hitPoint.triangleIndex].v[0]) {
			// First vertex of the triangle
			hitPoint.triangleBariCoord1 = 0.f;
			hitPoint.triangleBariCoord2 = 0.f;
		} else if (i == tris[hitPoint.triangleIndex].v[1]) {
			// Second vertex of the triangle
			hitPoint.triangleBariCoord1 = 1.f;
			hitPoint.triangleBariCoord2 = 0.f;
		} else {
			// Last vertex of the triangle
			hitPoint.triangleBariCoord1 = 0.f;
			hitPoint.triangleBariCoord2 = 1.f;
		}

		hitPoint.dpdu = dpdu[i];
		hitPoint.dpdv = dpdv[i];
		hitPoint.dndu = dndu[i];
		hitPoint.dndv = dndv[i];

		hitPoint.passThroughEvent = 0.f;
hitPoint.localToWorld = 		srcMesh.GetLocal2World(0.f);
		hitPoint.interiorVolume = nullptr;
		hitPoint.exteriorVolume = nullptr;
		hitPoint.objectID = 0;
		hitPoint.fromLight = false;
		hitPoint.intoObject = true;
		hitPoint.throughShadowTransparency = false;

		Vector disp;
		if (params.mapType == DisplacementShape::HIGHT_DISPLACEMENT)
			disp = (dispMap.GetFloatValue(hitPoint) * params.scale + params.offset) *
					Vector(hitPoint.shadeN);
		else {
			// Not using dispOffset parameter because it doesn't make very much sense
			// for vector displacement
			const Spectrum dispValue = dispMap.GetSpectrumValue(hitPoint) * params.scale;

			// Build the local reference system, uses shadeN, dpdu and dpdv
			const Frame frame = hitPoint.GetFrame();

			disp = frame.ToWorld(Vector(dispValue.c[binormalIndex], dispValue.c[tangentIndex], dispValue.c[normalIndex]));


			// I work on tangent space and in this case: R is an offset along
			// the tangent, G along the normal and B along the bitangent.
			// This is the Blender standard.
			//disp = frame.ToWorld(Vector(dispValue.c[2], dispValue.c[0], dispValue.c[1]));

			// This is the Mudbox standard.
			//disp = frame.ToWorld(Vector(dispValue.c[0], dispValue.c[2], dispValue.c[1]));
		}

		newVertices[i] = vertices[i] + disp;
	});

	return newVertices;
}

}  // namespace


DisplacementShape::DisplacementShape(luxrays::ExtTriangleMeshRef srcMesh, const Texture &dispMap,
		const Params &params) {
	SDL_LOG("Displacement shape " << srcMesh.GetName() << " with texture " << dispMap.GetName());

	// I need vertex normals
	if (!srcMesh.HasNormals())
		srcMesh.ComputeNormals();

	// I need vertex UVs for vector displacement
	if ((params.mapType == VECTOR_DISPLACEMENT) && !srcMesh.HasUVs(params.uvIndex))
		throw std::runtime_error("Displacement shape for vector displacement can be used only with mesh having UVs defined");

	const double startTime = WallClockTime();

	VertexBuffer newVertices = ComputeDisplacedVertices(srcMesh, dispMap, params);

	// Make a copy of the original mesh and overwrite vertex information
	//
	// The source normals are copied only if they are not about to be entirely
	// overwritten by ComputeNormals below
	shape = srcMesh.Copy(
		std::move(newVertices),
		std::nullopt,
		params.normalSmooth ? std::optional<NormalBuffer>(NormalBuffer()) : std::nullopt,
		std::nullopt,
		std::nullopt,
		std::nullopt
	);
 mesh = std::move(shape->ReleaseOwnedMeshes().front());
	if (params.normalSmooth)
		mesh->ComputeNormals();

	// For some debugging
	//mesh->Save("debug.ply");

	const double endTime = WallClockTime();
	SDL_LOG("Displacement time: " << (boost::format("%.3f") % (endTime - startTime)) << "secs");
}

// Entry point (static)
ShapeUPtr DisplacementShape::ApplyToShape(
		ShapeConstRef srcShape,
		const Texture &dispMap,
		const Params &params,
		const std::string &resultName
) {
	SDL_LOG("Displacement shape " << resultName << " with texture " << dispMap.GetName());

	if (srcShape.GetSubmeshCount() == 0)
		throw std::runtime_error("Displacement shape on an empty shape: " + resultName);

	// Submeshes sharing one point buffer are displaced ONCE on that common
	// buffer and share the displaced buffer (a Buffer copy shares storage),
	// so shared edges stay welded (watertight). Submeshes with their own
	// buffer (e.g. after a topology-changing modifier) are displaced per
	// buffer group. Normals/UVs are read from each group's first submesh.
	const auto &submeshes = srcShape.GetSubmeshes();
	// Each submesh is rebuilt as a transient light view on the shape (sharing
	// its canonical buffer, local data + map kept), so the per-buffer grouping
	// below still sees one group per shape
	std::vector<ExtTriangleMeshUPtr> views(submeshes.size());
	std::vector<ExtTriangleMesh *> work(submeshes.size());
	// Disjoint slots: each iteration writes only views[i]/work[i]
	tbb::parallel_for(tbb::blocked_range<std::size_t>(0, submeshes.size()),
		[&](const tbb::blocked_range<std::size_t> &r) {
			for (std::size_t i = r.begin(); i < r.end(); ++i) {
				views[i] = MakeGlobalView(submeshes[i].get(), srcShape);
				work[i] = views[i].get();
			}
		});
	std::unordered_map<const void *, std::vector<std::size_t>> groups;
	for (std::size_t i = 0; i < work.size(); ++i)
		groups[work[i]->GetVertexBuffer().Data()].push_back(i);

	// Displaced buffer per vertex-buffer group. The displacement is computed
	// PER SUBMESH (each submesh has its own dense per-vertex normals/UVs; a
	// global view would have zeroed rows for vertices owned by sibling
	// submeshes), then merged into the group's shared buffer: each point
	// takes the average of the displacements computed by all the submeshes
	// owning it (submeshes of a group own disjoint vertex ranges after
	// compaction, so usually exactly one).
	std::unordered_map<const void *, VertexBuffer> displacedPerGroup;
	for (auto &[bufPtr, indices] : groups) {
		const VertexBuffer &groupBuf = work[indices[0]]->GetVertexBuffer();
		const std::size_t P = groupBuf.Count();
		VertexBuffer disp(P);
		disp.Set(groupBuf);

		// Phase 1 (parallel, disjoint slots): per-submesh displaced vertices
		std::vector<VertexBuffer> localDisp(indices.size());
		tbb::parallel_for(tbb::blocked_range<std::size_t>(0, indices.size()),
			[&](const tbb::blocked_range<std::size_t> &r) {
				for (std::size_t li = r.begin(); li < r.end(); ++li) {
					ExtTriangleMesh &sm = submeshes[indices[li]].get();
					if (!sm.HasNormals())
						sm.ComputeNormals();
					if ((params.mapType == VECTOR_DISPLACEMENT) && !sm.HasUVs(params.uvIndex))
						throw std::runtime_error("Displacement shape for vector displacement can be used only with mesh having UVs defined");
					localDisp[li] = ComputeDisplacedVertices(sm, dispMap, params);
				}
			});

		// Ownership cardinality of the group, lockless/atomicless: T fixed
		// chunks with one count array each, merged with a fixed pairwise tree
		const std::size_t T = std::min<std::size_t>(8, std::max<std::size_t>(1, indices.size()));
		std::vector<std::vector<u_int>> chunkCard(T, std::vector<u_int>(P, 0));
		tbb::parallel_for(tbb::blocked_range<std::size_t>(0, T),
			[&](const tbb::blocked_range<std::size_t> &r) {
				for (std::size_t t = r.begin(); t < r.end(); ++t) {
					const std::size_t s0 = indices.size() * t / T;
					const std::size_t s1 = indices.size() * (t + 1) / T;
					auto &cc = chunkCard[t];
					for (std::size_t s = s0; s < s1; ++s) {
						const auto &map = submeshes[indices[s]].get().GetVertexMap();
						for (std::size_t l = 0; l < map.size(); ++l)
							++cc[map[l]];
					}
				}
			});
		std::vector<u_int> card;
		{
			std::vector<std::vector<u_int>> level = std::move(chunkCard);
			while (level.size() > 1) {
				const std::size_t n = level.size();
				const std::size_t half = n / 2;
				tbb::parallel_for(tbb::blocked_range<std::size_t>(0, half),
					[&](const tbb::blocked_range<std::size_t> &r) {
						for (std::size_t i = r.begin(); i < r.end(); ++i) {
							auto &dst = level[i];
							const auto &src = level[i + half];  // pair (i, i+half) merged into slot i
							for (std::size_t p = 0; p < P; ++p)
								dst[p] += src[p];
						}
					});
				if (n % 2)
					level[half] = std::move(level[n - 1]);
				level.resize(half + (n % 2));
			}
			card = std::move(level[0]);
		}

		// Phase 2a (parallel, disjoint): points owned by exactly ONE submesh
		// are written directly (card == 1 => exactly one writer per point)
		tbb::parallel_for(tbb::blocked_range<std::size_t>(0, indices.size()),
			[&](const tbb::blocked_range<std::size_t> &r) {
				for (std::size_t li = r.begin(); li < r.end(); ++li) {
					ExtTriangleMesh &sm = submeshes[indices[li]].get();
					const auto localVerts = sm.GetVertices();
					const auto &map = sm.GetVertexMap();
					const auto dispVerts = localDisp[li].GetObjects();
					for (std::size_t l = 0; l < map.size(); ++l) {
						const u_int g = map[l];
						if (card[g] == 1)
							disp[g] = groupBuf[g] + Vector(dispVerts[l] - localVerts[l]);
					}
				}
			});
		// Phase 2b (serial, seam points only, card >= 2): average the deltas.
		// Seam points are few, so a small map is cheaper than P-sized arrays
		std::unordered_map<u_int, std::pair<Vector, u_int>> seam;
		for (std::size_t li = 0; li < indices.size(); ++li) {
			ExtTriangleMesh &sm = submeshes[indices[li]].get();
			const auto localVerts = sm.GetVertices();
			const auto &map = sm.GetVertexMap();
			const auto dispVerts = localDisp[li].GetObjects();
			for (std::size_t l = 0; l < map.size(); ++l) {
				const u_int g = map[l];
				if (card[g] >= 2) {
					auto &e = seam[g];
					e.first += Vector(dispVerts[l] - localVerts[l]);
					++e.second;
				}
			}
		}
		for (const auto &[g, acc] : seam)
			disp[g] = groupBuf[g] + acc.first / acc.second;

		displacedPerGroup.emplace(bufPtr, std::move(disp));
	}

	auto result = std::make_unique<Shape>(resultName,
		displacedPerGroup[work[0]->GetVertexBuffer().Data()]);
	const bool single = work.size() == 1;
	// Assembly (parallel, disjoint slots; adoption stays serial and ordered)
	std::vector<ShapeUPtr> subShapes(work.size());
	tbb::parallel_for(tbb::blocked_range<std::size_t>(0, work.size()),
		[&](const tbb::blocked_range<std::size_t> &r) {
			for (std::size_t wi = r.begin(); wi < r.end(); ++wi) {
				ExtTriangleMesh &sm = submeshes[wi].get();
				const VertexBuffer &newVertices = displacedPerGroup[work[wi]->GetVertexBuffer().Data()];
				// The sub-shape owns the displaced buffer (a Buffer copy shares
				// the storage); the mesh is rebuilt COMPACTED on it through the
				// submesh's own vertex map, so it costs O(its own vertex count)
				auto subShape = std::make_unique<Shape>(sm.GetName(), VertexBuffer(newVertices));
				auto mesh = MakeCompactView(sm, *subShape, sm.GetVertexMap());
				if (params.normalSmooth)
					mesh->ComputeNormals();
				mesh->SetName(single ? resultName : resultName + "i" + ToString(wi));
				mesh->SetShapeName(resultName);
				subShape->AddSubmesh(std::move(mesh));
				subShapes[wi] = std::move(subShape);
			}
		});
	for (auto &subShape : subShapes)
		// Adopt the whole sub-shape: the mesh becomes a submesh of the result
		// and the sub-shape is kept alive (the mesh references it)
		result->AddSubshape(std::move(subShape));

	return result;
}

DisplacementShape::~DisplacementShape() {
}

ExtTriangleMeshUPtr DisplacementShape::RefineImpl(SceneConstRef scene) {
	return std::move(mesh);
}
// vim: autoindent noexpandtab tabstop=4 shiftwidth=4

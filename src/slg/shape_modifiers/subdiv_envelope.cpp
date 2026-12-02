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

#include "slg/shape_modifiers/subdiv_envelope.h"

#include <array>
#include <memory>

#include "slg/scene/scene.h"
#include "slg/scene/extmeshcache.h"

namespace slg {

using luxrays::ExtTriangleMesh;
using luxrays::ExtTriangleMeshUPtr;
using luxrays::TriangleBuffer;
using luxrays::Normal;
using luxrays::NormalBuffer;

//------------------------------------------------------------------------------
// BuildSubdivEnvelope
//------------------------------------------------------------------------------

// Collect the meshes sharing the same vertex buffer storage as srcMesh
static std::vector<const ExtTriangleMesh *> CollectPointBufferSiblings(
	SceneConstRef scene,
	const ExtTriangleMesh &srcMesh
) {
	const void *srcStorage = srcMesh.GetVertexBuffer().Data();

	std::vector<const ExtTriangleMesh *> siblings;
	for (const auto &name : scene.GetExtMeshes().GetExtMeshNames()) {
		auto &mesh = scene.GetExtMeshes().GetExtMesh(name);
		auto *triMesh = dynamic_cast<const ExtTriangleMesh *>(&mesh);
		if (triMesh && triMesh->GetVertexBuffer().Data() == srcStorage)
			siblings.push_back(triMesh);
	}
	return siblings;
}

ExtTriangleMeshUPtr BuildEnvelopeFromMeshes(
	const std::vector<const ExtTriangleMesh *> &siblings,
	SubdivCornerData *cornerData
) {
	if (siblings.empty())
		return nullptr;
	const ExtTriangleMesh &srcMesh = *siblings[0];

	// Union of all triangles (they all index the same shared point array)
	size_t totalTris = 0;
	for (const auto *m : siblings)
		totalTris += m->GetTotalTriangleCount();

	TriangleBuffer tris(totalTris);
	auto matSlots = std::make_shared<float[]>(totalTris);
	// Per-triangle AOV layers of the envelope (all layers, concatenated)
	std::array<bool, EXTMESH_MAX_DATA_COUNT> triAOVHas{};
	for (const auto *m : siblings)
		for (u_int l = 0; l < EXTMESH_MAX_DATA_COUNT; ++l)
			if (m->HasTriAOV(l))
				triAOVHas[l] = true;
	std::array<std::shared_ptr<float[]>, EXTMESH_MAX_DATA_COUNT> triAOVs;
	for (u_int l = 0; l < EXTMESH_MAX_DATA_COUNT; ++l)
		if (triAOVHas[l] && l != MATERIAL_TRI_AOV_INDEX)
			triAOVs[l] = std::make_shared<float[]>(totalTris);
	size_t offset = 0;
	for (const auto *m : siblings) {
		const auto srcTris = m->GetTriangles();
		// Views keep local triangle indices: remap to canonical through the
		// view's vertex map
		const auto &smap = m->GetVertexMap();
		for (size_t i = 0; i < srcTris.size(); ++i) {
			auto t = srcTris[i];
			for (u_int c = 0; c < 3; ++c)
				t.v[c] = smap[t.v[c]];
			tris[offset + i] = t;
		}

		// Per-face material slot of this submesh (default 0)
		const float defaultSlot = 0.f;
		if (m->HasTriAOV(MATERIAL_TRI_AOV_INDEX)) {
			const auto layer = m->GetTriAOVs(MATERIAL_TRI_AOV_INDEX);
			for (size_t i = 0; i < srcTris.size(); ++i)
				matSlots[offset + i] = layer[i];
		} else {
			for (size_t i = 0; i < srcTris.size(); ++i)
				matSlots[offset + i] = defaultSlot;
		}

		// All other per-triangle AOV layers are concatenated like the
		// triangles (0 where this submesh has no such layer)
		for (u_int l = 0; l < EXTMESH_MAX_DATA_COUNT; ++l) {
			if (l == MATERIAL_TRI_AOV_INDEX || !triAOVHas[l])
				continue;
			auto &dst = triAOVs[l];
			if (m->HasTriAOV(l)) {
				const auto layer = m->GetTriAOVs(l);
				for (size_t i = 0; i < srcTris.size(); ++i)
					dst[offset + i] = layer[i];
			} else {
				for (size_t i = 0; i < srcTris.size(); ++i)
					dst[offset + i] = 0.f;
			}
		}

		// Per-corner (face-varying) varying data: each face takes the values
		// of its own submesh at the face's points, so seams between submeshes
		// survive the merge (instead of the per-point first-non-zero merge)
		if (cornerData) {
			for (u_int l = 0; l < EXTMESH_MAX_DATA_COUNT; ++l) {
				if (m->HasUVs(l)) {
					if (cornerData->uvLayers.size() <= l)
						cornerData->uvLayers.resize(l + 1);
					auto &dst = cornerData->uvLayers[l];
					if (dst.size() < 3 * totalTris)
						dst.resize(3 * totalTris);
					const auto src = m->GetAllUVs().GetLayer(l);
					for (size_t i = 0; i < srcTris.size(); ++i)
						for (u_int c = 0; c < 3; ++c)
							dst[3 * (offset + i) + c] = src[srcTris[i].v[c]];
				}
				if (m->HasColors(l)) {
					if (cornerData->colorLayers.size() <= l)
						cornerData->colorLayers.resize(l + 1);
					auto &dst = cornerData->colorLayers[l];
					if (dst.size() < 3 * totalTris)
						dst.resize(3 * totalTris);
					const auto src = m->GetAllColors().GetLayer(l);
					for (size_t i = 0; i < srcTris.size(); ++i)
						for (u_int c = 0; c < 3; ++c)
							dst[3 * (offset + i) + c] = src[srcTris[i].v[c]];
				}
				if (m->HasAlphas(l)) {
					if (cornerData->alphaLayers.size() <= l)
						cornerData->alphaLayers.resize(l + 1);
					auto &dst = cornerData->alphaLayers[l];
					if (dst.size() < 3 * totalTris)
						dst.resize(3 * totalTris);
					const auto src = m->GetAllAlphas().GetLayer(l);
					for (size_t i = 0; i < srcTris.size(); ++i)
						for (u_int c = 0; c < 3; ++c)
							dst[3 * (offset + i) + c] = src[srcTris[i].v[c]];
				}
			}
		}
		offset += srcTris.size();
	}

	// Per-point varying data: each submesh only fills the points of its own
	// island (the rest is zero), so merge per point taking the first non-zero
	// value across siblings (at seams one side's value is kept). Zero normals
	// would otherwise produce NaN shading downstream.
	// The siblings are compact views (local rows + vertex map): scatter their
	// rows to canonical indices through their maps.
	const size_t numPoints = srcMesh.GetShape().GetVertices().Count();

	NormalBuffer normals;
	for (const auto *m : siblings) {
		if (!m->HasNormals())
			continue;
		const auto n = m->GetNormals();
		const auto &smap = m->GetVertexMap();
		if (!normals)
			normals.Allocate(numPoints);
		for (size_t l = 0; l < smap.size(); ++l) {
			const u_int c = smap[l];
			if (normals[c].LengthSquared() == 0.f && n[l].LengthSquared() > 0.f)
				normals[c] = n[l];
		}
	}

	// Same first-non-zero merge for the UV / color / alpha layers
	luxrays::ExtMeshProp<luxrays::UV> uvs;
	luxrays::ExtMeshProp<luxrays::Spectrum> cols;
	luxrays::ExtMeshProp<float> alphas;
	for (u_int l = 0; l < EXTMESH_MAX_DATA_COUNT; ++l) {
		for (const auto *m : siblings) {
			const auto &smap = m->GetVertexMap();
			if (m->HasUVs(l)) {
				const auto layer = m->GetAllUVs().GetLayer(l);
				if (!uvs.LayerHasValues(l)) {
					auto merged = std::make_shared<luxrays::UV[]>(numPoints);
					uvs.SetLayer(l, std::shared_ptr<luxrays::UV[]>(merged), numPoints);
				}
				auto cur = uvs.GetLayer(l);
				for (size_t li = 0; li < smap.size(); ++li) {
					const u_int c = smap[li];
					if (cur[c].u == 0.f && cur[c].v == 0.f && (layer[li].u != 0.f || layer[li].v != 0.f))
						cur[c] = layer[li];
				}
			}
			if (m->HasColors(l)) {
				const auto layer = m->GetAllColors().GetLayer(l);
				if (!cols.LayerHasValues(l)) {
					auto merged = std::make_shared<luxrays::Spectrum[]>(numPoints);
					cols.SetLayer(l, std::shared_ptr<luxrays::Spectrum[]>(merged), numPoints);
				}
				auto cur = cols.GetLayer(l);
				for (size_t li = 0; li < smap.size(); ++li) {
					const u_int c = smap[li];
					if (cur[c].Black() && !layer[li].Black())
						cur[c] = layer[li];
				}
			}
			if (m->HasAlphas(l)) {
				const auto layer = m->GetAllAlphas().GetLayer(l);
				if (!alphas.LayerHasValues(l)) {
					auto merged = std::make_shared<float[]>(numPoints);
					alphas.SetLayer(l, std::shared_ptr<float[]>(merged), numPoints);
				}
				auto cur = alphas.GetLayer(l);
				for (size_t li = 0; li < smap.size(); ++li) {
					const u_int c = smap[li];
					if (cur[c] == 0.f && layer[li] != 0.f)
						cur[c] = layer[li];
				}
			}
		}
	}

	// Per-point vertex AOV layers: same first-non-zero merge as the other
	// per-point data
	luxrays::ExtMeshProp<float> vertAOVs;
	for (u_int l = 0; l < EXTMESH_MAX_DATA_COUNT; ++l) {
		for (const auto *m : siblings) {
			if (!m->HasVertexAOV(l))
				continue;
			const auto layer = m->GetVertexAOVs(l);
			const auto &smap = m->GetVertexMap();
			if (!vertAOVs.LayerHasValues(l)) {
				auto merged = std::make_shared<float[]>(numPoints);
				vertAOVs.SetLayer(l, merged, numPoints);
			}
			auto cur = vertAOVs.GetLayer(l);
			for (size_t li = 0; li < smap.size(); ++li) {
				const u_int c = smap[li];
				if (cur[c] == 0.f && layer[li] != 0.f)
					cur[c] = layer[li];
			}
		}
	}

	// Sharing ctor: the envelope uses the same vertex storage as the submeshes
	auto envelope = std::make_unique<ExtTriangleMesh>(
		srcMesh.GetShape(),  // shares the source shape's canonical buffer
		std::move(tris),
		std::move(normals),
		uvs, cols, alphas
	);
	envelope->SetTriAOV(MATERIAL_TRI_AOV_INDEX, matSlots, totalTris);
	for (u_int l = 0; l < EXTMESH_MAX_DATA_COUNT; ++l) {
		if (triAOVHas[l] && l != MATERIAL_TRI_AOV_INDEX)
			envelope->SetTriAOV(l, triAOVs[l], totalTris);
		if (vertAOVs.LayerHasValues(l))
			envelope->SetVertexAOV(l, vertAOVs.GetLayer(l), numPoints);
	}
	envelope->SetName(srcMesh.GetName() + "_env");
	return envelope;
}

ExtTriangleMeshUPtr BuildSubdivEnvelope(
	SceneConstRef scene,
	const ExtTriangleMesh &srcMesh,
	SubdivCornerData *cornerData
) {
	const auto siblings = CollectPointBufferSiblings(scene, srcMesh);
	if (siblings.size() <= 1)
		return nullptr;  // no sharing: subdivide the source directly
	// Registered submeshes store compacted local triangles + a vertex map
	// into the shared canonical buffer: rebuild each sibling as a light view
	// on that shape (local data kept, map passthrough) before merging; the
	// envelope merge below scatters per-point data through the view maps
	std::vector<ExtTriangleMeshUPtr> views;
	std::vector<const ExtTriangleMesh *> viewPtrs;
	views.reserve(siblings.size());
	viewPtrs.reserve(siblings.size());
	const luxrays::Shape &shape = srcMesh.GetShape();
	for (const auto *sm : siblings) {
		views.push_back(luxrays::MakeGlobalView(*sm, shape));
		viewPtrs.push_back(views.back().get());
	}
	return BuildEnvelopeFromMeshes(viewPtrs, cornerData);
}

//------------------------------------------------------------------------------
// PropagateMaterialSlots
//------------------------------------------------------------------------------

void PropagateMaterialSlots(
	const ExtTriangleMesh &envelope,
	const std::vector<u_int> &triBaseFace,
	ExtTriangleMesh &subdivided
) {
	const auto srcSlots = envelope.GetTriAOVs(MATERIAL_TRI_AOV_INDEX);
	const size_t nTris = subdivided.GetTotalTriangleCount();
	assert(triBaseFace.size() == nTris);

	auto slots = std::make_shared<float[]>(nTris);
	for (size_t i = 0; i < nTris; ++i)
		slots[i] = srcSlots[triBaseFace[i]];
	subdivided.SetTriAOV(MATERIAL_TRI_AOV_INDEX, slots, nTris);
}

//------------------------------------------------------------------------------
// FilterByMaterialSlot
//------------------------------------------------------------------------------

// Build a submesh from the kept triangles of a (subdivided) mesh, sharing
// the vertex buffer. The result is COMPACTED (registered-mesh form): only the
// points used by the kept triangles are stored (local rows + a local->canonical
// vertex map), so the per-submesh cost is O(kept), not O(the Shape's canonical
// point count). When per-corner data is given, the per-point varying arrays
// (normals, UVs, colors, alphas) are rebuilt from the kept triangles' own
// corners, so a point shared with another submesh (seam) gets this submesh's
// value.
static ExtTriangleMeshUPtr FilterByKeptTriangles(
	const ExtTriangleMesh &mesh,
	const std::vector<size_t> &kept,
	const SubdivCornerData *corner
) {
	const auto allTris = mesh.GetTriangles();
	const size_t P = mesh.GetTotalVertexCount();

	// Canonical points used by the kept triangles -> local->canonical map of
	// the result (sorted by canonical index, so the result is deterministic)
	std::vector<char> used(P, 0);
	for (size_t k = 0; k < kept.size(); ++k)
		for (u_int c = 0; c < 3; ++c)
			used[allTris[kept[k]].v[c]] = 1;
	std::vector<u_int> map;  // local -> canonical
	std::vector<u_int> globalToLocal(P, NULL_INDEX);
	for (size_t g = 0; g < P; ++g)
		if (used[g]) {
			globalToLocal[g] = (u_int)map.size();
			map.push_back((u_int)g);
		}
	const size_t n = map.size();

	// Triangles remapped to local indices
	TriangleBuffer tris(kept.size());
	for (size_t k = 0; k < kept.size(); ++k) {
		auto t = allTris[kept[k]];
		for (u_int c = 0; c < 3; ++c)
			t.v[c] = globalToLocal[t.v[c]];
		tris[k] = t;
	}

	// Subset all existing triangle AOV layers (incl. the material slots)
	luxrays::ExtMeshProp<float> triAOVs;
	for (u_int l = 0; l < EXTMESH_MAX_DATA_COUNT; ++l) {
		if (!mesh.HasTriAOV(l))
			continue;
		const auto layer = mesh.GetTriAOVs(l);
		auto subset = std::make_shared<float[]>(kept.size());
		for (size_t i = 0; i < kept.size(); ++i)
			subset[i] = layer[kept[i]];
		triAOVs.SetLayer(l, subset, kept.size());
	}

	// Normals: when the subdivided mesh carries per-corner normals, rebuild
	// the per-point array from the corners of this slot's own triangles, so a
	// point shared with another submesh across a shading discontinuity
	// (crease / sharp edge, as split at Blender mesh import) gets this
	// side's normal. Otherwise gather the per-point array through the map.
	NormalBuffer normals;
	if (corner && !corner->normals.empty()) {
		normals.Allocate(n);
		if (mesh.HasNormals()) {
			const auto src = mesh.GetNormals();
			for (size_t l = 0; l < n; ++l)
				normals[l] = src[map[l]];
		} else {
			for (size_t l = 0; l < n; ++l)
				normals[l] = Normal(0.f, 0.f, 0.f);
		}
		for (size_t k = 0; k < kept.size(); ++k) {
			const auto &t = allTris[kept[k]];
			for (u_int c = 0; c < 3; ++c)
				normals[globalToLocal[t.v[c]]] = corner->normals[3 * kept[k] + c];
		}
	} else if (mesh.HasNormals()) {
		const auto src = mesh.GetNormals();
		normals.Allocate(n);
		for (size_t l = 0; l < n; ++l)
			normals[l] = src[map[l]];
	}

	// Per-vertex varying data (UVs, colors, alphas): same as the normals,
	// per-corner rebuild when corner data is available, otherwise gather
	// through the map
	luxrays::ExtMeshProp<luxrays::UV> uvs;
	luxrays::ExtMeshProp<luxrays::Spectrum> cols;
	luxrays::ExtMeshProp<float> alphas;
	for (u_int l = 0; l < EXTMESH_MAX_DATA_COUNT; ++l) {
		if (corner && l < corner->uvLayers.size() && !corner->uvLayers[l].empty()) {
			auto arr = std::make_shared<luxrays::UV[]>(n);
			for (size_t k = 0; k < kept.size(); ++k) {
				const auto &t = allTris[kept[k]];
				for (u_int c = 0; c < 3; ++c)
					arr[globalToLocal[t.v[c]]] = corner->uvLayers[l][3 * kept[k] + c];
			}
			uvs.SetLayer(l, arr, n);
		} else if (mesh.HasUVs(l)) {
			const auto src = mesh.GetAllUVs().GetLayer(l);
			auto arr = std::make_shared<luxrays::UV[]>(n);
			for (size_t li = 0; li < n; ++li)
				arr[li] = src[map[li]];
			uvs.SetLayer(l, arr, n);
		}
		if (corner && l < corner->colorLayers.size() && !corner->colorLayers[l].empty()) {
			auto arr = std::make_shared<luxrays::Spectrum[]>(n);
			for (size_t k = 0; k < kept.size(); ++k) {
				const auto &t = allTris[kept[k]];
				for (u_int c = 0; c < 3; ++c)
					arr[globalToLocal[t.v[c]]] = corner->colorLayers[l][3 * kept[k] + c];
			}
			cols.SetLayer(l, arr, n);
		} else if (mesh.HasColors(l)) {
			const auto src = mesh.GetAllColors().GetLayer(l);
			auto arr = std::make_shared<luxrays::Spectrum[]>(n);
			for (size_t li = 0; li < n; ++li)
				arr[li] = src[map[li]];
			cols.SetLayer(l, arr, n);
		}
		if (corner && l < corner->alphaLayers.size() && !corner->alphaLayers[l].empty()) {
			auto arr = std::make_shared<float[]>(n);
			for (size_t k = 0; k < kept.size(); ++k) {
				const auto &t = allTris[kept[k]];
				for (u_int c = 0; c < 3; ++c)
					arr[globalToLocal[t.v[c]]] = corner->alphaLayers[l][3 * kept[k] + c];
			}
			alphas.SetLayer(l, arr, n);
		} else if (mesh.HasAlphas(l)) {
			const auto src = mesh.GetAllAlphas().GetLayer(l);
			auto arr = std::make_shared<float[]>(n);
			for (size_t li = 0; li < n; ++li)
				arr[li] = src[map[li]];
			alphas.SetLayer(l, arr, n);
		}
	}

	// Local-data ctor: the arrays are already local-sized, the map is kept
	// as-is, only the mapped positions are materialized (n rows)
	auto filtered = std::make_unique<ExtTriangleMesh>(
		mesh.GetShape(),  // share the point storage
		std::move(tris),
		std::move(normals),
		uvs,
		cols,
		alphas,
		mesh.GetBevelRadius(),
		ExtTriangleMesh::LocalDataTag(),
		std::move(map)
	);
	for (u_int l = 0; l < EXTMESH_MAX_DATA_COUNT; ++l)
		if (triAOVs.LayerHasValues(l))
			filtered->SetTriAOV(l, triAOVs.GetLayer(l), kept.size());
	filtered->SetName(mesh.GetName());
	return filtered;
}

ExtTriangleMeshUPtr FilterByMaterialSlot(
	const ExtTriangleMesh &mesh,
	const int matSlot,
	const SubdivCornerData *corner
) {
	const auto slots = mesh.GetTriAOVs(MATERIAL_TRI_AOV_INDEX);
	const auto allTris = mesh.GetTriangles();
	const size_t nTris = allTris.size();

	std::vector<size_t> kept;
	kept.reserve(nTris);
	for (size_t i = 0; i < nTris; ++i)
		if (static_cast<int>(slots[i]) == matSlot)
			kept.push_back(i);

	return FilterByKeptTriangles(mesh, kept, corner);
}

ExtTriangleMeshUPtr FilterByFaceRange(
	const ExtTriangleMesh &mesh,
	const std::vector<u_int> &triBaseFace,
	const size_t face0,
	const size_t face1,
	const SubdivCornerData *corner
) {
	std::vector<size_t> kept;
	kept.reserve(triBaseFace.size());
	for (size_t i = 0; i < triBaseFace.size(); ++i)
		if (triBaseFace[i] >= face0 && triBaseFace[i] < face1)
			kept.push_back(i);

	return FilterByKeptTriangles(mesh, kept, corner);
}

}

// vim: autoindent noexpandtab tabstop=4 shiftwidth=4

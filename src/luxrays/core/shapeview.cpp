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

#include "luxrays/core/shape.h"
#include "luxrays/core/exttrianglemesh.h"

using namespace luxrays;

namespace luxrays {

// Gather one per-vertex attribute layer from the source rows to the result
// local rows (newToSrc: result local -> source local)
template <typename T>
static void GatherLayer(
	const ExtMeshProp<T> &srcProp,
	ExtMeshProp<T> &dstProp,
	const std::vector<u_int> &newToSrc
) {
	const size_t m = newToSrc.size();
	for (u_int l = 0; l < EXTMESH_MAX_DATA_COUNT; ++l) {
		if (!srcProp.LayerHasValues(l))
			continue;
		const auto src = srcProp.GetLayer(l);
		auto dst = std::make_shared<T[]>(m);
		for (size_t i = 0; i < m; ++i)
			dst[i] = src[newToSrc[i]];
		dstProp.SetLayer(l, std::shared_ptr<T[]>(dst), m);
	}
}

// Rebuild a submesh on `shape` through an explicit local->global map (map
// entries index shape's canonical buffer), compacted over the used points
// (the normal registered-mesh form). Used by MakeCompactView to rebase a
// modifier result submesh onto a merged result Shape. All per-vertex arrays
// are gathered directly to local rows through an inverse map: no
// canonical-sized (P) attribute arrays are ever allocated, so the cost is
// O(used + P) index arithmetic, not O(P x attribute size).
static ExtTriangleMeshUPtr BuildCompactView(
	const ExtTriangleMesh &mesh,
	const Shape &shape,
	const std::vector<u_int> &map,
	const u_int creaseOffset = 0
) {
	const size_t n = map.size();
	const size_t P = shape.GetVertices().Count();
	assert(mesh.GetTotalVertexCount() == n);

	const auto srcTris = mesh.GetTriangles();

	// Triangles remapped to canonical indices through the given map
	TriangleBuffer trisC(mesh.GetTotalTriangleCount());
	for (size_t i = 0; i < trisC.Count(); ++i)
		for (u_int c = 0; c < 3; ++c)
			trisC[i].v[c] = map[srcTris[i].v[c]];

	// Compaction of the map over the used canonical points (same rule as
	// CompactVertexData): newMap is the result local->canonical map, and
	// newToSrc maps each result local row back to the source local row
	std::vector<u_int> canonToSrc(P, NULL_INDEX);  // canonical -> source local
	for (size_t l = 0; l < n; ++l)
		canonToSrc[map[l]] = (u_int)l;
	std::vector<char> used(P, 0);
	for (const Triangle &t : trisC.GetObjects())
		for (u_int c = 0; c < 3; ++c)
			used[t.v[c]] = 1;
	std::vector<u_int> newMap;      // result local -> canonical
	std::vector<u_int> newToSrc;    // result local -> source local
	std::vector<u_int> canonToNew(P, NULL_INDEX);  // canonical -> result local
	for (size_t g = 0; g < P; ++g)
		if (used[g]) {
			canonToNew[g] = (u_int)newMap.size();
			newMap.push_back((u_int)g);
			newToSrc.push_back(canonToSrc[g]);
		}
	const size_t m = newMap.size();

	// Final triangles: canonical -> result local
	TriangleBuffer tris(trisC.Count());
	for (size_t i = 0; i < tris.Count(); ++i)
		for (u_int c = 0; c < 3; ++c)
			tris[i].v[c] = canonToNew[trisC[i].v[c]];

	// Normals, gathered from the source rows
	NormalBuffer normals;
	if (mesh.HasNormals()) {
		const auto src = mesh.GetNormals();
		normals.Allocate(m);
		for (size_t i = 0; i < m; ++i)
			normals[i] = src[newToSrc[i]];
	}

	// Per-vertex varying data, gathered to local rows
	ExtMeshProp<UV> uvs;
	ExtMeshProp<Spectrum> cols;
	ExtMeshProp<float> alphas;
	GatherLayer<UV>(mesh.GetAllUVs(), uvs, newToSrc);
	GatherLayer<Spectrum>(mesh.GetAllColors(), cols, newToSrc);
	GatherLayer<float>(mesh.GetAllAlphas(), alphas, newToSrc);

	// Local-data ctor: local triangles + local arrays + explicit map, only
	// the mapped positions are materialized (m rows)
	std::unique_ptr<ExtTriangleMesh> view = std::make_unique<ExtTriangleMesh>(
		shape,  // the mesh shares the Shape's canonical vertex buffer
		std::move(tris),
		std::move(normals),
		uvs, cols, alphas,
		0.f,    // bRadius
		ExtTriangleMesh::LocalDataTag(),
		std::move(newMap)
	);
	view->SetName(mesh.GetName());
	view->SetShapeName(mesh.GetShapeName());

	// Vertex AOVs, gathered to local rows
	for (u_int l = 0; l < EXTMESH_MAX_DATA_COUNT; ++l) {
		if (mesh.HasVertexAOV(l)) {
			const auto src = mesh.GetVertexAOVs(l);
			auto dst = std::make_shared<float[]>(m);
			for (size_t i = 0; i < m; ++i)
				dst[i] = src[newToSrc[i]];
			view->SetVertexAOV(l, std::shared_ptr<float[]>(dst), m);
		}
	}
	// Triangle AOVs are per-triangle: same indexing, copy as-is
	for (u_int l = 0; l < EXTMESH_MAX_DATA_COUNT; ++l)
		if (mesh.HasTriAOV(l))
			view->SetTriAOV(l, mesh.GetTriAOVs(l), mesh.GetTotalTriangleCount());

	// Creases are stored in canonical (global) indices already
	if (mesh.HasCreases()) {
		std::vector<u_int> pairs(mesh.GetCreasePairs());
		for (auto &p : pairs)
			p += creaseOffset;
		view->SetCreases(std::move(pairs), std::vector<float>(mesh.GetCreaseWeights()));
	}

	view->SetLocal2World(mesh.GetLocal2World(0.f));
	view->SetLegacyNegativeScale(mesh.IsLegacyNegativeScale());

	return view;
}

// Rebuild a submesh on the Shape (sharing its canonical vertex buffer) as a
// light working view for shape modifiers. The submesh's own local->canonical
// vertex map already indexes `shape`'s buffer (the registration invariant),
// so the local triangles and per-vertex attribute layers are kept as-is (a
// Buffer/ExtMeshProp copy shares the storage) and only the mapped positions
// are materialized (one row per local vertex). A view therefore costs O(its
// own vertex count), not O(the Shape's canonical point count). The view's
// vertex indices stay LOCAL: callers translate through GetVertexMap()
// wherever they need canonical indices.
ExtTriangleMeshUPtr MakeGlobalView(
	const ExtTriangleMesh &mesh,
	const Shape &shape
) {
	// Real copy of the triangles (a Buffer copy would share the storage, and
	// modifiers may rewrite the topology of a view in place)
	TriangleBuffer tris;
	tris.Allocate(mesh.GetTotalTriangleCount());
	tris.Set(mesh.GetTriangles());

	// Attribute layers are shared (modifiers never rewrite them in place on a
	// view); the mapped positions are private to the view
	NormalBuffer normals = mesh.GetNormals();  // copy shares the storage

	// A mesh with a vertex map gets a local view (LocalDataTag + map copy); a
	// global mesh (nullopt map) gets a view keeping canonical indices on the
	// shape (GlobalDataTag, identity)
	std::unique_ptr<ExtTriangleMesh> view;
	if (mesh.HasVertexMap()) {
		view = std::make_unique<ExtTriangleMesh>(
			shape,  // the view shares the Shape's canonical vertex buffer
			std::move(tris),
			std::move(normals),
			mesh.GetAllUVs(),
			mesh.GetAllColors(),
			mesh.GetAllAlphas(),
			mesh.GetBevelRadius(),
			ExtTriangleMesh::LocalDataTag(),
			std::vector<u_int>(*mesh.GetVertexMap())
		);
	} else {
		view = std::make_unique<ExtTriangleMesh>(
			shape,
			std::move(tris),
			std::move(normals),
			mesh.GetAllUVs(),
			mesh.GetAllColors(),
			mesh.GetAllAlphas(),
			mesh.GetBevelRadius(),
			ExtTriangleMesh::GlobalDataTag()
		);
	}
	view->SetName(mesh.GetName());
	view->SetShapeName(mesh.GetShapeName());

	for (u_int l = 0; l < EXTMESH_MAX_DATA_COUNT; ++l) {
		if (mesh.HasVertexAOV(l))
			view->SetVertexAOV(l, mesh.GetVertexAOVs(l), mesh.GetTotalVertexCount());
		if (mesh.HasTriAOV(l))
			view->SetTriAOV(l, mesh.GetTriAOVs(l), mesh.GetTotalTriangleCount());
	}
	// Creases are stored in canonical (global) indices already
	if (mesh.HasCreases())
		view->SetCreases(std::vector<u_int>(mesh.GetCreasePairs()),
			std::vector<float>(mesh.GetCreaseWeights()));

	view->SetLocal2World(mesh.GetLocal2World(0.f));
	view->SetLegacyNegativeScale(mesh.IsLegacyNegativeScale());

	return view;
}

// Rebuild a submesh on `shape` through an explicit local->global map (map
// entries index shape's canonical buffer, e.g. the submesh's own map composed
// with a buffer offset when rebasing a modifier result onto a merged Shape),
// compacted by the constructor: the normal registered-mesh form.
ExtTriangleMeshUPtr MakeCompactView(
	const ExtTriangleMesh &mesh,
	const Shape &shape,
	const std::vector<u_int> &map,
	const u_int creaseOffset
) {
	return BuildCompactView(mesh, shape, map, creaseOffset);
}

}  // namespace luxrays

// vim: autoindent noexpandtab tabstop=4 shiftwidth=4

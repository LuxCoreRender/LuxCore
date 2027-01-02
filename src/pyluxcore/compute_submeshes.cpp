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

// compute_submeshes_c(): weld coincident points, find varying-data islands
// (union-find over triangles via sorted edge occurrences), pack point-disjoint
// islands per material into submeshes, and gather the per-submesh
// varying data (candidate sharing test, last-write-wins gathers, per-submesh
// compaction, transform baking). The heavy stages run with the GIL released
// and use TBB (parallel sorts, union-find, per-group payload loop).

#include "compute_submeshes.h"

#include <tbb/parallel_for.h>
#include <tbb/scalable_allocator.h>
#include <tbb/parallel_sort.h>
#include <tbb/parallel_reduce.h>
#include <tbb/blocked_range.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <numeric>
#include <tuple>

#include "slg/utils/group_by_equivalence.h"

namespace {

// All containers allocated inside compute_submeshes_c use tbbmalloc: the
// function runs concurrently from several Python worker threads, and
// tbbmalloc serves each thread from its own cache, avoiding contention on
// glibc malloc's arenas. Same pattern as slg's group_by_equivalence.cpp.
// (The pybind11 signature below keeps std::vector, as pybind11 requires it.)
template <typename T>
using ScalableVector = std::vector<T, tbb::scalable_allocator<T>>;

using Clock = std::chrono::steady_clock;

struct StageTimer {
	ScalableVector<std::pair<std::string, double>> stages;
	StageTimer() { stages.reserve(16); }
	Clock::time_point t0 = Clock::now();
	void stage(const char *name) {
		auto now = Clock::now();
		stages.emplace_back(name, std::chrono::duration<double>(now - t0).count());
		t0 = now;
	}
};

//------------------------------------------------------------------------------
// Parallel argsort helpers (same semantics as pyluxcore's parallel_argsort:
// tbb::parallel_sort over (key, index) pairs, ties broken by index, so the
// result is deterministic)
//------------------------------------------------------------------------------

template <typename T>
ScalableVector<int64_t> argsort1(const T *keys, size_t n) {
	ScalableVector<std::pair<T, int64_t>> pairs(n);
	tbb::parallel_for(tbb::blocked_range<size_t>(0, n),
		[&](const tbb::blocked_range<size_t> &r) {
			for (size_t i = r.begin(); i < r.end(); ++i)
				pairs[i] = std::make_pair(keys[i], static_cast<int64_t>(i));
		});
	tbb::parallel_sort(pairs.begin(), pairs.end());
	ScalableVector<int64_t> out(n);
	tbb::parallel_for(tbb::blocked_range<size_t>(0, n),
		[&](const tbb::blocked_range<size_t> &r) {
			for (size_t i = r.begin(); i < r.end(); ++i)
				out[i] = pairs[i].second;
		});
	return out;
}

template <typename T, typename U>
ScalableVector<int64_t> argsort2(const T *keys, const U *secondary, size_t n) {
	ScalableVector<std::tuple<T, U, int64_t>> items(n);
	tbb::parallel_for(tbb::blocked_range<size_t>(0, n),
		[&](const tbb::blocked_range<size_t> &r) {
			for (size_t i = r.begin(); i < r.end(); ++i)
				items[i] = std::make_tuple(keys[i], secondary[i], static_cast<int64_t>(i));
		});
	tbb::parallel_sort(items.begin(), items.end());
	ScalableVector<int64_t> out(n);
	tbb::parallel_for(tbb::blocked_range<size_t>(0, n),
		[&](const tbb::blocked_range<size_t> &r) {
			for (size_t i = r.begin(); i < r.end(); ++i)
				out[i] = std::get<2>(items[i]);
		});
	return out;
}

// Island union-find: the shared slg::equiv::GroupByEquivalenceLabels, which
// picks the sparse per-body DSU for sparse relation sets (the mesh island
// case: ~1.5 relations per triangle) and the dense per-body DSU otherwise.
// Returns dense labels in ascending root order.
ScalableVector<uint32_t> island_union_find_labels(size_t num_elements, const ScalableVector<slg::equiv::Relation> &rel) {
	std::vector<uint32_t> labels = slg::equiv::GroupByEquivalenceLabels(
		num_elements, std::span<const slg::equiv::Relation>(rel.data(), rel.size()));
	return ScalableVector<uint32_t>(labels.begin(), labels.end());
}


//------------------------------------------------------------------------------
// Weld: order-preserving float-bit keys, (x,y) packed into a uint64 sort key
// with z as secondary, -0.0 mapped to key 0 (same as the numpy version)
//------------------------------------------------------------------------------

inline uint32_t sortable_float_bits(float f) {
	uint32_t b;
	std::memcpy(&b, &f, 4);
	uint32_t key = (b >> 31) ? ~b : (b ^ 0x80000000u);
	if (b == 0x80000000u)
		key = 0;  // -0.0
	return key;
}

struct WeldResult {
	ScalableVector<float> points;         // [P, 3]
	ScalableVector<int64_t> first_index;  // [P]
	ScalableVector<int64_t> inverse;      // [V]
};

// NaN-aware exact weld (fallback path, mirrors np.unique(axis=0) semantics:
// NaNs compare equal to each other and sort last)
WeldResult weld_points_nan_fallback(const float *vp, size_t V) {
	struct Cmp {
		const float *vp;
		bool operator()(int64_t a, int64_t b) const {
			for (int c = 0; c < 3; ++c) {
				float x = vp[a * 3 + c], y = vp[b * 3 + c];
				bool anx = std::isnan(x), bny = std::isnan(y);
				if (anx && bny) continue;
				if (anx) return false;  // NaN sorts last
				if (bny) return true;
				if (x != y) return x < y;
			}
			return a < b;
		}
	};
	ScalableVector<int64_t> order(V);
	for (size_t i = 0; i < V; ++i) order[i] = (int64_t)i;
	std::sort(order.begin(), order.end(), Cmp{vp});
	WeldResult res;
	res.inverse.assign(V, 0);
	res.first_index.reserve(V);
	int64_t group = -1;
	for (size_t i = 0; i < V; ++i) {
		if (i == 0 || Cmp{vp}(order[i - 1], order[i])) {
			++group;
			res.first_index.push_back(order[i]);
		}
		res.inverse[order[i]] = group;
	}
	res.points.resize(res.first_index.size() * 3);
	for (size_t p = 0; p < res.first_index.size(); ++p)
		std::memcpy(&res.points[p * 3], &vp[res.first_index[p] * 3], 12);
	return res;
}

WeldResult weld_points(const float *vp, size_t V) {
	if (V == 0)
		return {};
	bool has_nan = tbb::parallel_reduce(
		tbb::blocked_range<size_t>(0, V),
		false,
		[&](const tbb::blocked_range<size_t> &r, bool init) {
			for (size_t i = r.begin(); i < r.end(); ++i)
				if (std::isnan(vp[i * 3]) || std::isnan(vp[i * 3 + 1]) || std::isnan(vp[i * 3 + 2]))
					return true;
			return init;
		},
		[](bool a, bool b) { return a || b; });
	if (has_nan)
		return weld_points_nan_fallback(vp, V);

	ScalableVector<uint32_t> kx(V), ky(V), kz(V);
	tbb::parallel_for(tbb::blocked_range<size_t>(0, V),
		[&](const tbb::blocked_range<size_t> &r) {
			for (size_t i = r.begin(); i < r.end(); ++i) {
				kx[i] = sortable_float_bits(vp[i * 3]);
				ky[i] = sortable_float_bits(vp[i * 3 + 1]);
				kz[i] = sortable_float_bits(vp[i * 3 + 2]);
			}
		});
	ScalableVector<uint64_t> key64(V);
	tbb::parallel_for(tbb::blocked_range<size_t>(0, V),
		[&](const tbb::blocked_range<size_t> &r) {
			for (size_t i = r.begin(); i < r.end(); ++i)
				key64[i] = (static_cast<uint64_t>(kx[i]) << 32) | ky[i];
		});
	ScalableVector<int64_t> order = argsort2<uint64_t, uint32_t>(key64.data(), kz.data(), V);

	WeldResult res;
	res.inverse.assign(V, 0);
	ScalableVector<char> boundary(V);
	tbb::parallel_for(tbb::blocked_range<size_t>(0, V),
		[&](const tbb::blocked_range<size_t> &r) {
			for (size_t i = r.begin(); i < r.end(); ++i) {
				if (i == 0)
					boundary[i] = 1;
				else {
					int64_t a = order[i - 1], b = order[i];
					boundary[i] = !(key64[a] == key64[b] && kz[a] == kz[b]);
				}
			}
		});
	int64_t num_points = 0;
	for (size_t i = 0; i < V; ++i)
		num_points += boundary[i];
	res.first_index.resize(num_points);
	res.points.resize(num_points * 3);
	int64_t group = -1;
	for (size_t i = 0; i < V; ++i) {
		if (boundary[i]) {
			++group;
			res.first_index[group] = order[i];
			std::memcpy(&res.points[group * 3], &vp[order[i] * 3], 12);
		}
		res.inverse[order[i]] = group;
	}
	return res;
}

//------------------------------------------------------------------------------
// 3x3 helpers for the transform baking
//------------------------------------------------------------------------------

double det3(const float m[9]) {
	return (double)m[0] * ((double)m[4] * m[8] - (double)m[5] * m[7])
		- (double)m[1] * ((double)m[3] * m[8] - (double)m[5] * m[6])
		+ (double)m[2] * ((double)m[3] * m[7] - (double)m[4] * m[6]);
}

void inv3(const float m[9], float out[9]) {
	double d = det3(m);
	double id = 1.0 / d;
	out[0] = (float)(id * ((double)m[4] * m[8] - (double)m[5] * m[7]));
	out[1] = (float)(id * ((double)m[2] * m[7] - (double)m[1] * m[8]));
	out[2] = (float)(id * ((double)m[1] * m[5] - (double)m[2] * m[4]));
	out[3] = (float)(id * ((double)m[5] * m[6] - (double)m[3] * m[8]));
	out[4] = (float)(id * ((double)m[0] * m[8] - (double)m[2] * m[6]));
	out[5] = (float)(id * ((double)m[2] * m[3] - (double)m[0] * m[5]));
	out[6] = (float)(id * ((double)m[3] * m[7] - (double)m[4] * m[6]));
	out[7] = (float)(id * ((double)m[1] * m[6] - (double)m[0] * m[7]));
	out[8] = (float)(id * ((double)m[0] * m[4] - (double)m[1] * m[3]));
}

//------------------------------------------------------------------------------
// Output structures
//------------------------------------------------------------------------------

// Deleter for buffers allocated with tbb::scalable_allocator (the payload
// loop runs in parallel over groups; tbbmalloc serves each thread from its
// own cache, avoiding contention on glibc malloc's arenas)
struct ScalableDeleter {
	size_t count;
	void operator()(float *p) const {
		tbb::scalable_allocator<float> a;
		a.deallocate(p, count);
	}
};

inline std::unique_ptr<float[], ScalableDeleter> scalable_float_array(size_t n) {
	tbb::scalable_allocator<float> a;
	return {a.allocate(n), ScalableDeleter{n}};
}

struct AttrRef {
	int cand = -1;                  // >= 0: shared candidate index, -1: owned buffer
	std::unique_ptr<float[], ScalableDeleter> owned; // [P, k] row-major, only when cand < 0
	size_t owned_size = 0;
};

struct SubmeshOut {
	std::string name;                 // mesh_key can be long (object name + pointer):
	                                  // a fixed buffer truncated the mat/island suffix,
	                                  // making submeshes overwrite each other
	bool points_is_name = false;      // share mode, not the first submesh
	std::string points_name;          // name of the first submesh (share mode)
	bool points_shared = false;       // share mode, first submesh (uses welded points)
	ScalableVector<float> points_owned;     // compact mode
	ScalableVector<uint32_t> triangles;     // [g, 3] flat, local indices
	ScalableVector<uint32_t> vertex_indices; // [countVertices] local->global (welded) point map, share mode
	size_t n_points = 0;              // countVertices: size of triangles' index space and of the attr arrays
	AttrRef normals;
	ScalableVector<AttrRef> uvs, colors, alphas;
	bool has_transform = false;
	float transform[16];
	bool has_creases = false;
	ScalableVector<uint32_t> crease_pairs;    // flat [2E]
	ScalableVector<float> crease_weights;     // [E]
	bool normals_pretransformed = false;
	uint32_t mat = 0;
	int slot = 0;
};

struct ComputeResult {
	ScalableVector<SubmeshOut> submeshes;
	ScalableVector<ScalableVector<float>> candidates;
	ScalableVector<int> candidate_cols;  // floats per row of each candidate
	ScalableVector<float> welded_points;
	StageTimer timer;
	size_t num_points = 0;
	size_t num_raw = 0;
	double duration = 0.0;
};

// Zero-copy wrap of an owned vector into a numpy array (the capsule keeps the
// vector alive as long as the array exists)
template <typename T, typename Vec>
py::array_t<T> wrap_owned(Vec &&vec, ScalableVector<py::ssize_t> shape) {
	using VecT = std::decay_t<Vec>;
	auto *holder = new VecT(std::move(vec));
	py::capsule cap(holder, [](void *p) { delete static_cast<VecT *>(p); });
	ScalableVector<py::ssize_t> strides(shape.size());
	py::ssize_t s = sizeof(T);
	for (size_t i = shape.size(); i-- > 0;) {
		strides[i] = s;
		s *= shape[i];
	}
	return py::array_t<T>(shape, strides, holder->data(), cap);
}

// Same as wrap_owned, but for an owned raw buffer. Rows that the submesh never
// references are zero-initialized at the allocation site (they can be read by
// consumers over the shared root buffer, e.g. the subdiv envelope merge)
template <typename T, typename Buf>
py::array_t<T> wrap_owned_buf(Buf &&buf, ScalableVector<py::ssize_t> shape) {
	T *data = buf.get();
	using BufT = std::decay_t<Buf>;
	auto *holder = new BufT(std::move(buf));
	py::capsule cap(holder, [](void *p) { delete static_cast<BufT *>(p); });
	ScalableVector<py::ssize_t> strides(shape.size());
	py::ssize_t s = sizeof(T);
	for (size_t i = shape.size(); i-- > 0;) {
		strides[i] = s;
		s *= shape[i];
	}
	return py::array_t<T>(shape, strides, data, cap);
}

// Local vertices of a submesh: used[local] is the welded point of a local
// vertex, local_idx[corner] is the local vertex of a triangle corner.
// An island can meet itself along a seam (e.g. the UV seam of a cylinder, or a
// sharp edge that ends inside a surface): the same welded point then has more
// than one UV/normal signature. Each signature needs its own local vertex,
// otherwise the last one written would overwrite the others.
void build_local_corners(const ScalableVector<int64_t> &gw,
		const ScalableVector<int64_t> &g_loops, const ScalableVector<float> &sig,
		const size_t K, ScalableVector<int64_t> &used, ScalableVector<int64_t> &local_idx) {
	used.assign(gw.begin(), gw.end());
	std::sort(used.begin(), used.end());
	used.erase(std::unique(used.begin(), used.end()), used.end());

	const size_t n_points = used.size();
	const size_t n_corners = gw.size();
	local_idx.resize(n_corners);
	// First loop of each local vertex, next local vertex of the same point
	ScalableVector<int64_t> first_loop(n_points, -1), next(n_points, -1);
	for (size_t i = 0; i < n_corners; ++i) {
		const float *s = &sig[g_loops[i] * K];
		int64_t l = std::lower_bound(used.begin(), used.begin() + n_points, gw[i]) - used.begin();
		while (first_loop[l] >= 0 &&
				std::memcmp(&sig[first_loop[l] * K], s, K * sizeof(float)) != 0) {
			if (next[l] < 0) {
				next[l] = (int64_t)used.size();
				used.push_back(gw[i]);
				first_loop.push_back(-1);
				next.push_back(-1);
			}
			l = next[l];
		}
		if (first_loop[l] < 0)
			first_loop[l] = g_loops[i];
		local_idx[i] = l;
	}
}

}  // namespace

py::tuple compute_submeshes_c(
	py::array_t<float, py::array::c_style | py::array::forcecast> vertex_points,
	py::array_t<uint32_t, py::array::c_style | py::array::forcecast> loop_vertices,
	py::array_t<float, py::array::c_style | py::array::forcecast> loop_normals,
	py::array_t<uint32_t, py::array::c_style | py::array::forcecast> triangle_loops,
	py::array_t<uint32_t, py::array::c_style | py::array::forcecast> loop_triangle_materials,
	std::vector<py::array_t<float, py::array::c_style | py::array::forcecast>> loop_uvs,
	std::vector<py::array_t<float, py::array::c_style | py::array::forcecast>> color_attrs,
	std::vector<std::string> color_domains,
	py::object edge_verts,
	py::object edge_crease,
	py::object transform,
	bool is_viewport_render,
	bool use_instancing,
	bool share_points,
	std::string mesh_key,
	bool columnar)
{
	// ---- validate shapes and grab raw pointers (GIL held) ----
	if (vertex_points.ndim() != 2 || vertex_points.shape(1) != 3)
		throw std::runtime_error("compute_submeshes_c: vertex_points must be [V,3] float32");
	if (loop_normals.ndim() != 2 || loop_normals.shape(1) != 3)
		throw std::runtime_error("compute_submeshes_c: loop_normals must be [L,3] float32");
	if (triangle_loops.ndim() != 2 || triangle_loops.shape(1) != 3)
		throw std::runtime_error("compute_submeshes_c: triangle_loops must be [T,3] uint32");

	const size_t V = vertex_points.shape(0);
	const size_t L = loop_vertices.shape(0);
	const size_t T = triangle_loops.shape(0);
	if (loop_normals.shape(0) != L)
		throw std::runtime_error("compute_submeshes_c: loop_normals/loop_vertices length mismatch");
	if (loop_triangle_materials.shape(0) != T)
		throw std::runtime_error("compute_submeshes_c: loop_triangle_materials length mismatch");
	const size_t n_uv = loop_uvs.size();
	for (size_t i = 0; i < n_uv; ++i) {
		if (loop_uvs[i].ndim() != 2 || loop_uvs[i].shape(0) != L || loop_uvs[i].shape(1) != 2)
			throw std::runtime_error("compute_submeshes_c: loop_uvs layers must be [L,2] float32");
	}
	if (color_attrs.size() != color_domains.size())
		throw std::runtime_error("compute_submeshes_c: color_attrs/color_domains length mismatch");

	const float *vp = vertex_points.data();
	const uint32_t *lv = loop_vertices.data();
	float *ln = loop_normals.mutable_data();
	const uint32_t *tl = triangle_loops.data();
	const uint32_t *mats = loop_triangle_materials.data();
	ScalableVector<const float *> uv_ptrs(n_uv);
	for (size_t i = 0; i < n_uv; ++i)
		uv_ptrs[i] = loop_uvs[i].data();
	ScalableVector<const float *> col_ptrs(color_attrs.size());
	ScalableVector<size_t> col_rows(color_attrs.size());
	for (size_t i = 0; i < color_attrs.size(); ++i) {
		if (color_attrs[i].ndim() != 2 || color_attrs[i].shape(1) != 4)
			throw std::runtime_error("compute_submeshes_c: color_attrs layers must be [N,4] float32");
		col_ptrs[i] = color_attrs[i].data();
		col_rows[i] = color_attrs[i].shape(0);
	}

	const int32_t *ev = nullptr;
	const float *ec = nullptr;
	size_t E = 0;
	// NOTE: these holders must outlive the block: with forcecast, py::cast may
	// produce a CONVERTED COPY (e.g. uint32 -> int32) owned by the holder —
	// if the holder dies at the end of the if-block, ev/ec dangle and the
	// crease pass reads freed memory (random OOB, data-dependent crashes)
	py::array_t<int32_t, py::array::c_style | py::array::forcecast> ev_arr;
	py::array_t<float, py::array::c_style | py::array::forcecast> ec_arr;
	bool has_edge_verts = !edge_verts.is_none();
	if (has_edge_verts) {
		ev_arr = py::cast<py::array_t<int32_t, py::array::c_style | py::array::forcecast>>(edge_verts);
		if (ev_arr.ndim() != 2 || ev_arr.shape(1) != 2)
			throw std::runtime_error("compute_submeshes_c: edge_verts must be [E,2] int32");
		E = ev_arr.shape(0);
		ev = ev_arr.data();
		if (!edge_crease.is_none()) {
			ec_arr = py::cast<py::array_t<float, py::array::c_style | py::array::forcecast>>(edge_crease);
			if ((size_t)ec_arr.shape(0) != E)
				throw std::runtime_error("compute_submeshes_c: edge_crease length mismatch");
			ec = ec_arr.data();
		}
	}

	float xform[16] = {0};
	bool has_xform = !transform.is_none();
	if (has_xform) {
		auto t_arr = py::cast<py::array_t<float, py::array::c_style | py::array::forcecast>>(transform);
		if (t_arr.ndim() != 2 || t_arr.shape(0) != 4 || t_arr.shape(1) != 4)
			throw std::runtime_error("compute_submeshes_c: transform must be [4,4] float32");
		std::memcpy(xform, t_arr.data(), sizeof(xform));
	}

	// ---- compute (GIL released) ----
	ComputeResult R;
	{
		Py_BEGIN_ALLOW_THREADS
		auto wall0 = Clock::now();

		// --- weld ---
		WeldResult W = weld_points(vp, V);
		R.welded_points = std::move(W.points);
		const ScalableVector<int64_t> first_index = std::move(W.first_index);
		const ScalableVector<int64_t> weld_inverse = std::move(W.inverse);
		const size_t P = R.welded_points.size() / 3;
		R.num_points = P;
		R.num_raw = V;
		R.timer.stage("weld");

		// --- per-loop signature: uv layers + shading normal ---
		const size_t K = 2 * n_uv + 3;
		ScalableVector<float> sig(L * K);
		tbb::parallel_for(tbb::blocked_range<size_t>(0, L),
			[&](const tbb::blocked_range<size_t> &r) {
				for (size_t l = r.begin(); l < r.end(); ++l) {
					float *dst = &sig[l * K];
					for (size_t u = 0; u < n_uv; ++u) {
						dst[2 * u] = uv_ptrs[u][l * 2];
						dst[2 * u + 1] = uv_ptrs[u][l * 2 + 1];
					}
					dst[2 * n_uv] = ln[l * 3];
					dst[2 * n_uv + 1] = ln[l * 3 + 1];
					dst[2 * n_uv + 2] = ln[l * 3 + 2];
				}
			});

		// --- edge creases (remapped to welded point ids, deduped) ---
		// Python: keep = crease > 0; keys over kept edges; np.unique(keys,
		// return_index=True) -> first kept occurrence per unique key, ordered
		// by sorted key
		ScalableVector<uint32_t> crease_pairs;
		ScalableVector<float> crease_weights;
		if (has_edge_verts) {
			ScalableVector<uint64_t> keys;
			ScalableVector<int64_t> w0, w1;
			ScalableVector<float> cw;
			keys.reserve(E);
			w0.reserve(E);
			w1.reserve(E);
			cw.reserve(E);
			for (size_t e = 0; e < E; ++e) {
				if (!ec || !(ec[e] > 0.0f))
					continue;
				int64_t a = weld_inverse[ev[e * 2]];
				int64_t b = weld_inverse[ev[e * 2 + 1]];
				uint64_t lo = (uint64_t)std::min(a, b), hi = (uint64_t)std::max(a, b);
				keys.push_back((lo << 32) | hi);
				w0.push_back(a);
				w1.push_back(b);
				cw.push_back(ec[e]);
			}
			const size_t nk = keys.size();
			ScalableVector<int64_t> order = nk ? argsort1<uint64_t>(keys.data(), nk) : ScalableVector<int64_t>();
			ScalableVector<size_t> first;
			first.reserve(nk);
			for (size_t i = 0; i < nk; ++i)
				if (i == 0 || keys[order[i]] != keys[order[i - 1]])
					first.push_back((size_t)order[i]);
			// 'first' is already in sorted-key order; np.unique(return_index)
			// gives the first occurrence per unique value which, for a stable
			// sort, is the first element of each run
			crease_pairs.resize(first.size() * 2);
			crease_weights.resize(first.size());
			for (size_t i = 0; i < first.size(); ++i) {
				size_t e = first[i];
				crease_pairs[2 * i] = (uint32_t)w0[e];
				crease_pairs[2 * i + 1] = (uint32_t)w1[e];
				float w = cw[e] * 10.0f;
				crease_weights[i] = w > 10.0f ? 10.0f : w;
			}
		}
		R.timer.stage("creases");

		// --- edge occurrences ---
		const size_t n_occ = T * 3;
		ScalableVector<int64_t> loop_welded(L);
		tbb::parallel_for(tbb::blocked_range<size_t>(0, L),
			[&](const tbb::blocked_range<size_t> &r) {
				for (size_t l = r.begin(); l < r.end(); ++l)
					loop_welded[l] = weld_inverse[lv[l]];
			});
		ScalableVector<int64_t> e_key(n_occ), e_lo(n_occ), e_hi(n_occ), l_lo(n_occ), l_hi(n_occ);
		tbb::parallel_for(tbb::blocked_range<size_t>(0, T),
			[&](const tbb::blocked_range<size_t> &r) {
				for (size_t t = r.begin(); t < r.end(); ++t) {
					// edges (c0,c1), (c1,c2), (c2,c0) -- same layout as
					// np.stack([tl, np.roll(tl,-1,axis=1)], axis=2).reshape(-1,2)
					for (int j = 0; j < 3; ++j) {
						size_t occ = t * 3 + j;
						int64_t la = tl[t * 3 + j];
						int64_t lb = tl[t * 3 + (j + 1) % 3];
						int64_t wa = loop_welded[la], wb = loop_welded[lb];
						if (wa > wb) {
							e_lo[occ] = wb; e_hi[occ] = wa;
							l_lo[occ] = lb; l_hi[occ] = la;
						} else {
							e_lo[occ] = wa; e_hi[occ] = wb;
							l_lo[occ] = la; l_hi[occ] = lb;
						}
						e_key[occ] = e_lo[occ] * (int64_t)P + e_hi[occ];
					}
				}
			});

		ScalableVector<int64_t> order = T ? argsort1<int64_t>(e_key.data(), n_occ) : ScalableVector<int64_t>();
		ScalableVector<int64_t> k_s(n_occ);
		if (T) {
			tbb::parallel_for(tbb::blocked_range<size_t>(0, n_occ),
				[&](const tbb::blocked_range<size_t> &r) {
					for (size_t i = r.begin(); i < r.end(); ++i)
						k_s[i] = e_key[order[i]];
				});
		}
		R.timer.stage("edge_sort");

		// triangle of each loop / occurrence
		ScalableVector<int64_t> tri_of_loop(L, 0);
		ScalableVector<int64_t> tri_of_sorted(n_occ);
		if (T) {
			tbb::parallel_for(tbb::blocked_range<size_t>(0, T),
				[&](const tbb::blocked_range<size_t> &r) {
					for (size_t t = r.begin(); t < r.end(); ++t) {
						for (int j = 0; j < 3; ++j) {
							tri_of_sorted[t * 3 + j] = (int64_t)t;
							tri_of_loop[tl[t * 3 + j]] = (int64_t)t;
						}
					}
				});
			ScalableVector<int64_t> tmp = tri_of_sorted;
			tbb::parallel_for(tbb::blocked_range<size_t>(0, n_occ),
				[&](const tbb::blocked_range<size_t> &r) {
					for (size_t i = r.begin(); i < r.end(); ++i)
						tri_of_sorted[i] = tmp[order[i]];
				});
		}

		// union pairs over triangles across shared edges with matching sigs
		ScalableVector<slg::equiv::Relation> pairs;
		if (T) {
			pairs.reserve(n_occ / 2 + 1);
			ScalableVector<char> join(n_occ, 0);
			const size_t sig_bytes = K * 4;
			tbb::parallel_for(tbb::blocked_range<size_t>(1, n_occ),
				[&](const tbb::blocked_range<size_t> &r) {
					for (size_t i = r.begin(); i < r.end(); ++i) {
						if (k_s[i] != k_s[i - 1])
							continue;
						const float *sa = &sig[l_lo[order[i]] * K];
						const float *sb = &sig[l_lo[order[i - 1]] * K];
						const float *ha = &sig[l_hi[order[i]] * K];
						const float *hb = &sig[l_hi[order[i - 1]] * K];
						if (std::memcmp(sa, sb, sig_bytes) == 0 && std::memcmp(ha, hb, sig_bytes) == 0)
							join[i] = 1;
					}
				});
			for (size_t i = 1; i < n_occ; ++i)
				if (join[i])
					pairs.emplace_back((uint32_t)tri_of_sorted[i], (uint32_t)tri_of_sorted[i - 1]);
		}
		ScalableVector<int64_t> island;
		if (T) {
			ScalableVector<uint32_t> labels = island_union_find_labels(T, pairs);
			island.assign(labels.begin(), labels.end());
		}
		R.timer.stage("union_find");

		// NOTE: no small-island merge here. Islands are connected components
		// over shared edges with identical UV/normal signatures, so two
		// adjacent islands always differ in varying data on their shared
		// edge; merging them would make the per-point last-write-wins gather
		// overwrite one side's UVs/normals (visible texture corruption).
		// The submesh-count control is the disjoint-point packing below.
		R.timer.stage("islands");

		// loop island
		ScalableVector<int64_t> loop_island(L);
		if (T) {
			tbb::parallel_for(tbb::blocked_range<size_t>(0, L),
				[&](const tbb::blocked_range<size_t> &r) {
					for (size_t l = r.begin(); l < r.end(); ++l)
						loop_island[l] = island[tri_of_loop[l]];
				});
		}
		int64_t n_islands = 1;
		if (T)
			for (size_t t = 0; t < T; ++t)
				n_islands = std::max(n_islands, island[t] + 1);
		R.timer.stage("loop_island");

		// --- pack point-disjoint islands into the same submesh ---
		// Islands that share no welded point have no varying-data conflict
		// (the per-point gathers below never write the same point from two
		// packed islands), so they can live in one submesh. Islands sharing
		// a welded point stay in separate submeshes: their signatures differ
		// on the shared edge and packing them would corrupt UVs/normals via
		// the last-write-wins gather. Greedy coloring of the "shares a
		// welded point" graph over (material, island) nodes — conflicts are
		// only relevant within the same material, since submeshes are per
		// material.
		ScalableVector<int64_t> pack(T);
		int64_t n_packs = 1;
		if (T) {
			int64_t max_mat = 0;
			for (size_t t = 0; t < T; ++t)
				max_mat = std::max(max_mat, (int64_t)mats[t]);
			// per-island welded points, per-point (island, mat) incidences
			ScalableVector<ScalableVector<int64_t>> island_points(n_islands);
			ScalableVector<ScalableVector<std::pair<int64_t, uint32_t>>> point_islands(P);
			for (size_t l = 0; l < L; ++l) {
				const size_t t = (size_t)tri_of_loop[l];
				const int64_t isl = island[t];
				const int64_t p = loop_welded[l];
				island_points[isl].push_back(p);
				point_islands[p].emplace_back(isl, mats[t]);
			}
			const int64_t n_keys = (max_mat + 1) * n_islands;
			ScalableVector<int64_t> color(n_keys, -1);
			ScalableVector<char> forbidden;
			for (size_t t = 0; t < T; ++t) {
				const uint32_t mat = mats[t];
				const int64_t key = (int64_t)mat * n_islands + island[t];
				if (color[key] >= 0)
					continue;
				if ((int64_t)forbidden.size() < n_packs)
					forbidden.resize(n_packs, 0);
				std::fill(forbidden.begin(), forbidden.begin() + n_packs, 0);
				for (int64_t p : island_points[island[t]])
					for (const auto &pm : point_islands[p])
						if (pm.second == mat) {
							const int64_t c = color[(int64_t)pm.second * n_islands + pm.first];
							if (c >= 0 && c < (int64_t)forbidden.size())
								forbidden[c] = 1;
						}
				int64_t c = 0;
				while (c < n_packs && forbidden[c])
					++c;
				color[key] = c;
				if (c == n_packs)
					++n_packs;
			}
			for (size_t t = 0; t < T; ++t)
				pack[t] = color[(int64_t)mats[t] * n_islands + island[t]];
		}
		R.timer.stage("pack");

		// --- group triangles by (material, pack) ---
		// one sort of tri_key + split by boundary: members end up in ascending
		// triangle order within each group, groups in ascending key order
		// (same as np.unique(return_inverse) + argsort/nonzero in numpy)
		ScalableVector<int64_t> tri_key(T);
		if (T) {
			tbb::parallel_for(tbb::blocked_range<size_t>(0, T),
				[&](const tbb::blocked_range<size_t> &r) {
					for (size_t t = r.begin(); t < r.end(); ++t)
						tri_key[t] = (int64_t)mats[t] * n_packs + pack[t];
				});
		}
		ScalableVector<int64_t> g_order = T ? argsort1<int64_t>(tri_key.data(), T) : ScalableVector<int64_t>();
		ScalableVector<int64_t> group_start, group_key;
		group_start.reserve(T);
		group_key.reserve(T);
		for (size_t i = 0; i < T; ++i) {
			if (i == 0 || tri_key[g_order[i]] != tri_key[g_order[i - 1]]) {
				group_start.push_back((int64_t)i);
				group_key.push_back(tri_key[g_order[i]]);
			}
		}
		const size_t G = group_start.size();
		R.timer.stage("group");

		// --- bake the transform into points + pre-rotate normals ---
		bool normals_pretransformed = false;
		bool has_mesh_transform = false;
		float mesh_transform[16] = {0};
		if (!is_viewport_render && !use_instancing && has_xform) {
			std::memcpy(mesh_transform, xform, sizeof(xform));
			has_mesh_transform = true;
			float rot[9] = {
				xform[0], xform[1], xform[2],
				xform[4], xform[5], xform[6],
				xform[8], xform[9], xform[10]};
			if (det3(rot) > 0.0) {
				float rinv[9];
				inv3(rot, rinv);
				// points: p' = p @ R^T + t   (p'[j] = sum_k p[k] * R[j][k] + t[j])
				tbb::parallel_for(tbb::blocked_range<size_t>(0, P),
					[&](const tbb::blocked_range<size_t> &r) {
						for (size_t p = r.begin(); p < r.end(); ++p) {
							float *dst = &R.welded_points[p * 3];
							float px = dst[0], py = dst[1], pz = dst[2];
							for (int j = 0; j < 3; ++j)
								dst[j] = px * rot[j * 3] + py * rot[j * 3 + 1] + pz * rot[j * 3 + 2]
									+ xform[j * 4 + 3];
						}
					});
				// normals: n' = n @ Rinv then normalize (n'[j] = sum_k n[k] * Rinv[k][j])
				tbb::parallel_for(tbb::blocked_range<size_t>(0, L),
					[&](const tbb::blocked_range<size_t> &r) {
						for (size_t l = r.begin(); l < r.end(); ++l) {
							float *n = &ln[l * 3];
							float nx = n[0], ny = n[1], nz = n[2];
							float rx = nx * rinv[0] + ny * rinv[3] + nz * rinv[6];
							float ry = nx * rinv[1] + ny * rinv[4] + nz * rinv[7];
							float rz = nx * rinv[2] + ny * rinv[5] + nz * rinv[8];
							float norm = std::sqrt(rx * rx + ry * ry + rz * rz);
							float inv = 1.0f / std::max(norm, 1e-30f);
							n[0] = rx * inv;
							n[1] = ry * inv;
							n[2] = rz * inv;
						}
					});
				has_mesh_transform = false;
				normals_pretransformed = true;
			}
		}
		R.timer.stage("transform");

		// --- per-object shared candidate arrays ---
		// layout: uv layers (k=2 each), normal (k=3), then per color attr:
		// CORNER -> rgb (k=3) + alpha (k=1) candidates; POINT -> welded
		// pt_rgb (k=3) + pt_alpha (k=1)
		// cand[loop_welded[l]] = loop_data[l], last writer wins (loop order)
		auto make_candidate = [&](const float *loop_data, size_t k) {
			ScalableVector<float> cand(P * k, 0.0f);
			for (size_t l = 0; l < L; ++l)
				std::memcpy(&cand[loop_welded[l] * k], &loop_data[l * k], k * 4);
			return cand;
		};
		const size_t n_cand = n_uv + 1 + 2 * color_attrs.size();
		R.candidates.reserve(n_cand);
		R.candidate_cols.reserve(n_cand);
		for (size_t u = 0; u < n_uv; ++u) {
			R.candidates.push_back(make_candidate(uv_ptrs[u], 2));
			R.candidate_cols.push_back(2);
		}
		R.candidates.push_back(make_candidate(ln, 3));
		R.candidate_cols.push_back(3);
		const int NORMAL_CAND = (int)R.candidates.size() - 1;

		// contiguous corner color arrays (rgb/alpha) per CORNER attr
		ScalableVector<ScalableVector<float>> corner_rgb_store(color_attrs.size());
		ScalableVector<ScalableVector<float>> corner_alpha_store(color_attrs.size());
		ScalableVector<const float *> corner_rgb(color_attrs.size(), nullptr);
		ScalableVector<const float *> corner_alpha(color_attrs.size(), nullptr);
		ScalableVector<int> color_cand_rgb(color_attrs.size(), -1);
		ScalableVector<int> color_cand_alpha(color_attrs.size(), -1);
		ScalableVector<int> point_cand_rgb(color_attrs.size(), -1);
		ScalableVector<int> point_cand_alpha(color_attrs.size(), -1);
		for (size_t i = 0; i < color_attrs.size(); ++i) {
			if (color_domains[i] == "CORNER") {
				size_t n = col_rows[i];
				corner_rgb_store[i].resize(n * 3);
				corner_alpha_store[i].resize(n);
				for (size_t l = 0; l < n; ++l) {
					corner_rgb_store[i][l * 3] = col_ptrs[i][l * 4];
					corner_rgb_store[i][l * 3 + 1] = col_ptrs[i][l * 4 + 1];
					corner_rgb_store[i][l * 3 + 2] = col_ptrs[i][l * 4 + 2];
					corner_alpha_store[i][l] = col_ptrs[i][l * 4 + 3];
				}
				corner_rgb[i] = corner_rgb_store[i].data();
				corner_alpha[i] = corner_alpha_store[i].data();
				R.candidates.push_back(make_candidate(corner_rgb[i], 3));
				R.candidate_cols.push_back(3);
				color_cand_rgb[i] = (int)R.candidates.size() - 1;
				R.candidates.push_back(make_candidate(corner_alpha[i], 1));
				R.candidate_cols.push_back(1);
				color_cand_alpha[i] = (int)R.candidates.size() - 1;
			} else if (color_domains[i] == "POINT") {
				// per-vertex colors welded once: colors[first_index], split rgb/alpha
				ScalableVector<float> rgb(P * 3), alpha(P);
				for (size_t p = 0; p < P; ++p) {
					const float *src = &col_ptrs[i][first_index[p] * 4];
					rgb[p * 3] = src[0];
					rgb[p * 3 + 1] = src[1];
					rgb[p * 3 + 2] = src[2];
					alpha[p] = src[3];
				}
				R.candidates.push_back(std::move(rgb));
				R.candidate_cols.push_back(3);
				point_cand_rgb[i] = (int)R.candidates.size() - 1;
				R.candidates.push_back(std::move(alpha));
				R.candidate_cols.push_back(1);
				point_cand_alpha[i] = (int)R.candidates.size() - 1;
			} else {
				throw std::runtime_error("compute_submeshes_c: unhandled color domain '" + color_domains[i] + "'");
			}
		}
		R.timer.stage("candidates");

		// --- per-submesh payloads (parallel over groups) ---
		R.submeshes.resize(G);
		tbb::parallel_for(tbb::blocked_range<size_t>(0, G),
			[&](const tbb::blocked_range<size_t> &gr) {
				for (size_t g = gr.begin(); g < gr.end(); ++g) {
					int64_t gkey = group_key[g];
					uint32_t mat = (uint32_t)(gkey / n_packs);
					uint32_t isl = (uint32_t)(gkey % n_packs);
					int64_t g_start = group_start[g];
					int64_t g_end = (g + 1 < G) ? group_start[g + 1] : (int64_t)T;
					size_t g_n = (size_t)(g_end - g_start);

					SubmeshOut &sm = R.submeshes[g];
					sm.uvs.reserve(n_uv);
					sm.colors.reserve(color_attrs.size());
					sm.alphas.reserve(color_attrs.size());
					char suffix[16];
				snprintf(suffix, sizeof(suffix), "%03ui%03u", mat, isl);
				sm.name = mesh_key + suffix;
					sm.mat = mat;
					sm.slot = (int)g + 1;
					sm.normals_pretransformed = normals_pretransformed;

					// this group's loops and welded corners
					ScalableVector<int64_t> g_loops(g_n * 3);
					ScalableVector<int64_t> gw(g_n * 3);
					for (size_t j = 0; j < g_n; ++j) {
						int64_t t = g_order[g_start + j];
						for (int c = 0; c < 3; ++c) {
							int64_t loop = tl[t * 3 + c];
							g_loops[j * 3 + c] = loop;
							gw[j * 3 + c] = loop_welded[loop];
						}
					}

					if (share_points) {
						// Local indexing over the shared root buffer: the submesh stores
						// only its referenced points. vertex_indices[local] is the welded
						// (global) point index; triangles and all attribute arrays are
						// indexed locally (0..n_used-1 == countVertices).
						ScalableVector<int64_t> used, local_idx;
						build_local_corners(gw, g_loops, sig, K, used, local_idx);
						const size_t n_used = used.size();
						sm.n_points = n_used;
						sm.vertex_indices.resize(n_used);
						for (size_t i = 0; i < n_used; ++i)
							sm.vertex_indices[i] = (uint32_t)used[i];
						sm.triangles.resize(g_n * 3);
						for (size_t i = 0; i < g_n * 3; ++i)
							sm.triangles[i] = (uint32_t)local_idx[i];
						// every used row is written (each row comes from a corner), so the
						// compact arrays are fully initialized -- no sentinel rows
						auto submesh_attr = [&](const float *loop_data, size_t k) -> AttrRef {
							AttrRef ref;
							ref.owned = scalable_float_array(n_used * k);
							ref.owned_size = n_used * k;
							for (size_t i = 0; i < g_n * 3; ++i)
								std::memcpy(&ref.owned[local_idx[i] * k], &loop_data[g_loops[i] * k], k * 4);
							return ref;
						};
						for (size_t u = 0; u < n_uv; ++u)
							sm.uvs.push_back(submesh_attr(uv_ptrs[u], 2));
						sm.normals = submesh_attr(ln, 3);
						for (size_t i = 0; i < color_attrs.size(); ++i) {
							if (color_domains[i] == "POINT") {
								AttrRef r, a;
								r.owned = scalable_float_array(n_used * 3);
								r.owned_size = n_used * 3;
								a.owned = scalable_float_array(n_used);
								a.owned_size = n_used;
								const float *prgb = R.candidates[point_cand_rgb[i]].data();
								const float *pal = R.candidates[point_cand_alpha[i]].data();
								for (size_t q = 0; q < n_used; ++q) {
									std::memcpy(&r.owned[q * 3], &prgb[used[q] * 3], 12);
									a.owned[q] = pal[used[q]];
								}
								sm.colors.push_back(std::move(r));
								sm.alphas.push_back(std::move(a));
							} else {
								sm.colors.push_back(submesh_attr(corner_rgb[i], 3));
								sm.alphas.push_back(submesh_attr(corner_alpha[i], 1));
							}
						}
						if (g == 0) {
							sm.points_shared = true;
							sm.has_transform = has_mesh_transform;
							if (has_mesh_transform)
								std::memcpy(sm.transform, mesh_transform, sizeof(sm.transform));
						} else {
							sm.points_is_name = true;
							sm.points_name = R.submeshes[0].name;
						}
						sm.has_creases = has_edge_verts;
						if (sm.has_creases) {
							sm.crease_pairs = crease_pairs;
							sm.crease_weights = crease_weights;
						}
					} else {
						// compact: unique used welded points, local remap
						ScalableVector<int64_t> used, local_idx;
						build_local_corners(gw, g_loops, sig, K, used, local_idx);
						const size_t n_used = used.size();
						sm.n_points = n_used;
						sm.triangles.resize(g_n * 3);
						for (size_t i = 0; i < g_n * 3; ++i)
							sm.triangles[i] = (uint32_t)local_idx[i];
						sm.points_owned.resize(n_used * 3);
						for (size_t i = 0; i < n_used; ++i)
							std::memcpy(&sm.points_owned[i * 3], &R.welded_points[used[i] * 3], 12);
						sm.has_transform = has_mesh_transform;
						if (has_mesh_transform)
							std::memcpy(sm.transform, mesh_transform, sizeof(sm.transform));
						auto compact_attr = [&](const float *loop_data, size_t k) -> AttrRef {
							AttrRef ref;
							ref.owned = scalable_float_array(n_used * k);
							ref.owned_size = n_used * k;
							for (size_t i = 0; i < g_n * 3; ++i)
								std::memcpy(&ref.owned[local_idx[i] * k], &loop_data[g_loops[i] * k], k * 4);
							return ref;
						};
						for (size_t u = 0; u < n_uv; ++u)
							sm.uvs.push_back(compact_attr(uv_ptrs[u], 2));
						sm.normals = compact_attr(ln, 3);
						for (size_t i = 0; i < color_attrs.size(); ++i) {
							if (color_domains[i] == "POINT") {
								AttrRef r, a;
								r.owned = scalable_float_array(n_used * 3);
								r.owned_size = n_used * 3;
								a.owned = scalable_float_array(n_used);
								a.owned_size = n_used;
								const float *prgb = R.candidates[point_cand_rgb[i]].data();
								const float *pal = R.candidates[point_cand_alpha[i]].data();
								for (size_t p = 0; p < n_used; ++p) {
									std::memcpy(&r.owned[p * 3], &prgb[used[p] * 3], 12);
									a.owned[p] = pal[used[p]];
								}
								sm.colors.push_back(std::move(r));
								sm.alphas.push_back(std::move(a));
							} else {
								sm.colors.push_back(compact_attr(corner_rgb[i], 3));
								sm.alphas.push_back(compact_attr(corner_alpha[i], 1));
							}
						}
						// no creases without subdivision
					}
				}
			});
		R.timer.stage("payloads");

		R.duration = std::chrono::duration<double>(Clock::now() - wall0).count();
		Py_END_ALLOW_THREADS
	}

	// ---- wrap results into python objects (GIL held) ----
	ScalableVector<py::array> cand_arrays(R.candidates.size());
	for (size_t i = 0; i < R.candidates.size(); ++i)
		cand_arrays[i] = wrap_owned<float>(std::move(R.candidates[i]),
			{(py::ssize_t)R.num_points, (py::ssize_t)R.candidate_cols[i]});
	py::array welded_arr = wrap_owned<float>(std::move(R.welded_points),
		{(py::ssize_t)R.num_points, 3});

	auto wrap_attr = [&](AttrRef &ref, size_t P, int k) -> py::array {
		if (ref.cand >= 0)
			return py::reinterpret_borrow<py::array>(cand_arrays[ref.cand]);
		return wrap_owned_buf<float>(std::move(ref.owned), {(py::ssize_t)P, (py::ssize_t)k});
	};

	py::dict info;
	info["duration"] = R.duration;
	info["num_points"] = (py::ssize_t)R.num_points;
	info["num_raw"] = (py::ssize_t)R.num_raw;
	py::dict stages;
	for (auto &s : R.timer.stages)
		stages[s.first.c_str()] = s.second;
	info["stages"] = stages;

	const size_t G = R.submeshes.size();

	if (columnar) {
		// Columnar result: one flat buffer per attribute kind plus per-submesh
		// offsets, instead of one dict (with ~8 numpy arrays) per submesh.
		// Scene.DefineShapeExt accepts this form directly; it avoids a pybind
		// round-trip per submesh in both directions (e.g. 202k dicts -> ~10
		// arrays for an object exported as hundreds of thousands of parts)
		py::dict col;
		col["columnar"] = true;

		py::list names;
		py::array_t<int32_t> mats((py::ssize_t)G), slots((py::ssize_t)G);
		auto mats_u = mats.mutable_unchecked<1>();
		auto slots_u = slots.mutable_unchecked<1>();
		for (size_t g = 0; g < G; ++g) {
			names.append(py::cast(R.submeshes[g].name));
			mats_u(g) = (int32_t)R.submeshes[g].mat;
			slots_u(g) = (int32_t)R.submeshes[g].slot;
		}

		size_t total_tri = 0, total_rows = 0, total_vi = 0;
		for (auto &sm : R.submeshes) {
			total_tri += sm.triangles.size();
			total_rows += sm.n_points;
			total_vi += sm.vertex_indices.size();
		}
		py::array_t<uint32_t> triangles((py::ssize_t)total_tri);
		py::array_t<int64_t> tri_off((py::ssize_t)(G + 1));
		py::array_t<int64_t> row_off((py::ssize_t)(G + 1));
		py::array_t<uint32_t> vindices((py::ssize_t)total_vi);
		py::array_t<int64_t> vi_off((py::ssize_t)(G + 1));
		py::array_t<float> normals((py::ssize_t)(total_rows * 3));
		const size_t n_uv = G ? R.submeshes[0].uvs.size() : 0;
		const size_t n_col = G ? R.submeshes[0].colors.size() : 0;
		std::vector<py::array_t<float>> uv_layers(n_uv), col_layers(n_col), alpha_layers(n_col);
		for (size_t u = 0; u < n_uv; ++u) uv_layers[u] = py::array_t<float>((py::ssize_t)(total_rows * 2));
		for (size_t c = 0; c < n_col; ++c) {
			col_layers[c] = py::array_t<float>((py::ssize_t)(total_rows * 3));
			alpha_layers[c] = py::array_t<float>((py::ssize_t)total_rows);
		}
		py::array_t<float> points;
		if (!share_points)
			points = py::array_t<float>((py::ssize_t)(total_rows * 3));

		uint32_t *tri_ptr = triangles.mutable_data();
		int64_t *tri_off_ptr = tri_off.mutable_data();
		int64_t *row_off_ptr = row_off.mutable_data();
		uint32_t *vi_ptr = vindices.mutable_data();
		int64_t *vi_off_ptr = vi_off.mutable_data();
		float *nrm_ptr = normals.mutable_data();
		std::vector<float *> uv_ptrs(n_uv), col_ptrs(n_col), alpha_ptrs(n_col);
		for (size_t u = 0; u < n_uv; ++u) uv_ptrs[u] = uv_layers[u].mutable_data();
		for (size_t c = 0; c < n_col; ++c) {
			col_ptrs[c] = col_layers[c].mutable_data();
			alpha_ptrs[c] = alpha_layers[c].mutable_data();
		}
		float *pts_ptr = share_points ? nullptr : points.mutable_data();

		int64_t tri_acc = 0, row_acc = 0, vi_acc = 0;
		for (size_t g = 0; g < G; ++g) {
			auto &sm = R.submeshes[g];
			tri_off_ptr[g] = tri_acc;
			row_off_ptr[g] = row_acc;
			vi_off_ptr[g] = vi_acc;
			std::memcpy(tri_ptr + tri_acc, sm.triangles.data(), sm.triangles.size() * sizeof(uint32_t));
			tri_acc += (int64_t)sm.triangles.size();
			std::memcpy(vi_ptr + vi_acc, sm.vertex_indices.data(), sm.vertex_indices.size() * sizeof(uint32_t));
			vi_acc += (int64_t)sm.vertex_indices.size();
			std::memcpy(nrm_ptr + row_acc * 3, sm.normals.owned.get(), sm.n_points * 3 * sizeof(float));
			for (size_t u = 0; u < n_uv; ++u)
				std::memcpy(uv_ptrs[u] + row_acc * 2, sm.uvs[u].owned.get(), sm.n_points * 2 * sizeof(float));
			for (size_t c = 0; c < n_col; ++c) {
				std::memcpy(col_ptrs[c] + row_acc * 3, sm.colors[c].owned.get(), sm.n_points * 3 * sizeof(float));
				std::memcpy(alpha_ptrs[c] + row_acc, sm.alphas[c].owned.get(), sm.n_points * sizeof(float));
			}
			if (!share_points)
				std::memcpy(pts_ptr + row_acc * 3, sm.points_owned.data(), sm.n_points * 3 * sizeof(float));
			row_acc += (int64_t)sm.n_points;
		}
		tri_off_ptr[G] = tri_acc;
		row_off_ptr[G] = row_acc;
		vi_off_ptr[G] = vi_acc;

		col["names"] = names;
		col["mats"] = mats;
		col["slots"] = slots;
		col["triangles"] = triangles;
		col["tri_offsets"] = tri_off;
		col["row_offsets"] = row_off;
		col["vertex_indices"] = vindices;
		col["vi_offsets"] = vi_off;
		col["normals"] = normals;
		py::list uvs_l, cols_l, alphas_l;
		for (auto &a : uv_layers) uvs_l.append(a);
		for (auto &a : col_layers) cols_l.append(a);
		for (auto &a : alpha_layers) alphas_l.append(a);
		col["uvs"] = uvs_l;
		col["colors"] = cols_l;
		col["alphas"] = alphas_l;
		col["points"] = share_points ? py::object(welded_arr) : py::object(points);
		col["share_points"] = share_points;
		if (G && R.submeshes[0].has_transform)
			col["transformation"] = wrap_owned<float>(
				ScalableVector<float>(R.submeshes[0].transform, R.submeshes[0].transform + 16), {4, 4});
		else
			col["transformation"] = py::none();
		if (G && R.submeshes[0].has_creases) {
			col["crease_pairs"] = wrap_owned<uint32_t>(std::move(R.submeshes[0].crease_pairs),
				{(py::ssize_t)R.submeshes[0].crease_pairs.size()});
			col["crease_weights"] = wrap_owned<float>(std::move(R.submeshes[0].crease_weights),
				{(py::ssize_t)R.submeshes[0].crease_weights.size()});
		} else {
			col["crease_pairs"] = py::none();
			col["crease_weights"] = py::none();
		}
		col["normals_pretransformed"] = G ? R.submeshes[0].normals_pretransformed : false;
		return py::make_tuple(col, info);
	}

	py::list payloads;
	for (auto &sm : R.submeshes) {
		py::dict d;
		d["name"] = sm.name;
		if (sm.points_is_name)
			d["points"] = py::cast(sm.points_name);
		else if (sm.points_shared)
			d["points"] = welded_arr;
		else
			d["points"] = wrap_owned<float>(std::move(sm.points_owned), {(py::ssize_t)sm.n_points, 3});
		d["triangles"] = wrap_owned<uint32_t>(std::move(sm.triangles),
			{(py::ssize_t)(sm.triangles.size() / 3), 3});
		if (!sm.vertex_indices.empty())
			d["vertex_indices"] = wrap_owned<uint32_t>(std::move(sm.vertex_indices),
				{(py::ssize_t)sm.vertex_indices.size()});
		else
			d["vertex_indices"] = py::none();
		d["normals"] = wrap_attr(sm.normals, sm.n_points, 3);
		py::list uvs, colors, alphas;
		for (auto &a : sm.uvs) uvs.append(wrap_attr(a, sm.n_points, 2));
		for (auto &a : sm.colors) colors.append(wrap_attr(a, sm.n_points, 3));
		for (auto &a : sm.alphas) alphas.append(wrap_attr(a, sm.n_points, 1));
		d["uvs"] = uvs;
		d["colors"] = colors;
		d["alphas"] = alphas;
		if (sm.has_transform)
			d["transformation"] = wrap_owned<float>(
				ScalableVector<float>(sm.transform, sm.transform + 16), {4, 4});
		else
			d["transformation"] = py::none();
		if (sm.has_creases) {
			d["crease_pairs"] = wrap_owned<uint32_t>(std::move(sm.crease_pairs),
				{(py::ssize_t)sm.crease_pairs.size()});
			d["crease_weights"] = wrap_owned<float>(std::move(sm.crease_weights),
				{(py::ssize_t)sm.crease_weights.size()});
		} else {
			d["crease_pairs"] = py::none();
			d["crease_weights"] = py::none();
		}
		d["normals_pretransformed"] = sm.normals_pretransformed;
		d["mat"] = sm.mat;
		d["slot"] = sm.slot;
		payloads.append(d);
	}

	return py::make_tuple(payloads, info);
}

// vim: autoindent noexpandtab tabstop=4 shiftwidth=4

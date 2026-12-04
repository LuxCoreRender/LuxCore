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

// Only compile this file if the feature is enabled

#include <vector>
#include <limits>
#include <cstdint>
#include <array>
#include <atomic>
#include <bit>
#include <algorithm>
#include <cstring> // for memset
#include <cmath> // for sqrt, round
#include <functional>
#include <span>
#include <unordered_map>

#include <oneapi/tbb.h>

#include <boost/format.hpp>

#include "luxrays/usings.h"
#include "luxrays/core/exttrianglemesh.h"
#include "luxrays/core/shape.h"
#include "slg/shape_modifiers/simplify.h"
#include "slg/utils/group_by_equivalence.h"
#include "slg/cameras/camera.h"

//------------------------------------------------------------------------------
//
// The following code is based on Sven Forstmann's quadric mesh simplification
// code (https://github.com/sp4cerat/Fast-Quadric-Mesh-Simplification)
// and heavily modified for LuxCoreRender
//
// Papers at https://mgarland.org/research/quadrics.html

/////////////////////////////////////////////
//
// Mesh Simplification Tutorial
//
// (C) by Sven Forstmann in 2014
//
// The original code is distributed under the MIT License: the license
// notice is at the end of this file. The LuxCoreRender modifications
// of this file are distributed under the Apache License, Version 2.0
// (the header of this file).
//
// https://github.com/sp4cerat/Fast-Quadric-Mesh-Simplification
//
// 5/2016: Chris Rorden created minimal version for OSX/Linux/Windows compile
//
// 10/2026: Howetuft implemented an original, parallel, lock-free, optimized
//          version of the algorithm,
//
// Many new aspects are introduced:
// - original parallel, lock free algorithm, heavily relying on new original
//   concept of "closure" (connected components of conflict graph)
// - closure imbalencement by grid partitioning
// - extensive use of oneTBB (parallel for, scan, reduce and sort)
// - memory optimization for parallel tasks: scalable allocations and
//   cache alignment
// - lock free CSR index construction (count, prefix, disjoint scatter)
//   for the parallel passes
// - use of SIMD
// - float computation optimization
// - efficient long tail handling (drain)
// - error driven generations: the algorithm halts on error-level - not on
//   count of decimated vertices nor loop limit. The rank cut of the first
//   iteration fixes the threshold of the drain, and a stall above the target
//   starts a recalibrated new generation that converges on the target
// - incremental evaluation on the drain: only the triangles touched by
//   the previous collapses are re-evaluated, and the kept candidates
//   stay in a maintained list instead of a mesh rescan
// - deferred compaction and reference rebuild, amortized behind a
//   garbage threshold
//
// The result is more than an order of magnitude faster than the single
// threaded original on the large stress meshes.
//




// NOTICE - the general principles of this implementation
//
// This is the multithreaded successor of the single threaded
// implementation (simplify_old.cpp), restructured around one hard
// constraint: it must take exactly the same decisions, with no lock
// and no atomic in the algorithm itself (the internals of TBB
// excepted), reproducible run after run.
//
// Each iteration evaluates the collapse error of the corners of every
// triangle and collapses the candidates below a fixed error threshold
// E. The first iteration of a generation sets E through a rank cut of
// the lowest error candidates, sized after the target; the iterations
// repeat below E until the mesh has nothing cheaper left (the
// homogeneous error property at E), the target triangle count is
// reached, or a drain stalled above the target starts a new
// generation with a recalibrated cut. The principles every step
// follows:
//
// 1. Determinism comes from the structure, never from
// synchronization. The parallel phases write disjoint targets (every
// triangle fills only its own slot, every scatter bucket only its own
// range), the prefixes come from the final pass of
// tbb::parallel_scan (it carries the exact running value a serial
// scan would produce), and the candidate keys are unique (the error
// bits and the triangle index packed in one word), so the selected
// set is a well defined prefix whatever the sort algorithm or the
// thread scheduling is. A step that can not be structured this way
// stays serial.
//
// 2. One record, one writer. The flags are one byte per record and
// never bit packed (the read-modify-write of a shared byte would
// race between threads), the per thread scratch (histograms,
// reference tails) is written by its thread only and combined
// serially, and the few shared writes are idempotent (storing the
// same byte twice loses nothing). The per thread buffers are cache
// aligned (no false sharing), the short lived multithreaded buffers
// come from the TBB scalable allocator (no heap contention).
//
// 3. The closure is the unit of parallel work. The candidates whose
// collapses conflict form the connected components of a conflict
// graph, built by a lock free Union-Find over the relations
// (GroupByEquivalence). One closure is processed serially by one
// thread - nothing else touches its triangles, so no lock is needed
// - and the closures are processed in parallel. The giant closures
// are broken geometrically: the candidates whose star spans several
// regions are deferred, which disconnects the graph at the region
// seams (dropping by error can not break it, every error band keeps
// alternate paths through the triangle cliques).
//
// 4. The data follows the passes. The mesh fields live in
// homogeneous arrays (structure of arrays), one array per field, so
// every pass streams only what it uses; the fields always consumed
// together (the corner indices, the corner errors) are interleaved
// so they travel in one cache line and move in one block. Every
// index (the references, the dense ids) is built with the same CSR
// pattern: count, prefix, disjoint scatter.
//
// 5. Serial is a measured decision, not a default. The pass that
// stays serial (the candidate extraction of the sort) is the one
// where the parallel variant measured slower. The kept list
// maintenance of the drain was a serial pass of the same kind once -
// its parallel form (survivor and re-entry gathers over ascending
// sources, joined by a linear merge, so no sort) measured faster and
// replaced it. The CSR count and fill of the
// reference build are the one accepted exception to the lock
// free rule: they run parallel on relaxed fetch_adds, and a per
// vertex canonical sort restores the ascending star order of the
// serial build, so the result stays bit identical. The closure
// scatter needed no exception: its domain is small, so the fixed
// chunk boundary pattern (count, prefix, disjoint scatter)
// parallelizes it without any atomic, and the chunked candidates
// keep the ascending order of the serial scatter by construction.
// The compaction and the candidate gather are parallel through a
// compaction index built by a parallel scan (the out of place
// gather, one field at a time, is race free where no lock free
// partition of the in place move exists) and through the same
// fixed chunk boundaries.
//
// 6. The float expressions are frozen in place. FMA contraction is
// context dependent: the same expression compiled in another context
// rounds differently, and one different rounding changes the
// decisions. The quadric accumulation went through exactly this
// shift when it was parallelized (the vertex-centric star sum adds
// the same triangles in the same order, but the geometry normals
// are computed by another pass and their last bits move): the
// shift is a measured, accepted re-baseline, and every change
// near the remaining float paths is either integer only or
// re-verified against the reference run.
//
// 7. Every change is verified against the reference run: the per
// iteration kept, deferred and closure counts and the final face
// count must match bit for bit, over several runs, before the change
// is kept.
//
// The main steps of the algorithm:
//
// 0. Initialization (once): the source mesh is copied into the
//    structure of arrays, the geometry normals are computed by a
//    parallel triangle pass, the quadric of every vertex is
//    accumulated from the plane quadrics of its star (parallel,
//    vertex-centric - the re-baselined step of principle 6), the
//    collapse errors of all triangle corners are evaluated
//    (parallel) and the border vertices are identified (parallel).
//
// 1. Mesh update (every iteration, deferred behind a garbage
//    threshold): while the appended star segments and the orphaned
//    entries of the deleted triangles stay under one eighth of the
//    live references, the compaction and the reference rebuild are
//    skipped entirely (the drain iterations then cost nothing per
//    mesh step). When the threshold trips, the surviving triangle
//    fields are gathered out of place through a compaction index
//    built by a parallel scan (one field at a time, cache aligned,
//    the mesh array swapped with its scratch) and the vertex ->
//    triangle reference list is rebuilt with the CSR pattern
//    (count, prefix, fill: the count and fill run parallel on
//    relaxed fetch_adds, the one atomics exception, and a per
//    vertex canonical sort restores the ascending star order
//    of the serial build). The appends of the collapse waves are
//    merged into the reference base at the end of every wave, so
//    the star walks of the next phase always read one segment.
//
// 2. Candidate evaluation (parallel, one slot per triangle): every
//    triangle records the corner with the lowest collapse error,
//    screened by the border rules and the two flip tests. The error
//    and the collapse point are the ones the last error update
//    recorded on the same vertex state: the evaluation only reads.
//    Once the kept batch falls below one percent of the live mesh
//    (the drain), the evaluation becomes incremental: the collapses
//    of the previous iteration invalidated exactly the records of
//    the touched triangles (the welds are the only changes), and
//    recomputing exactly those reproduces the full screening. The
//    candidate gather folds the selection threshold in the same
//    step (the threshold lives in the error word of the packed key)
//    and, on the drain, reads a maintained list of the kept
//    candidates instead of scanning the mesh: the list is repaired
//    by parallel survivor and re-entry gathers (both sources
//    ascending, so the runs merge linearly - no sort) and the
//    compactions remap it.
//
// 3. Selection: every candidate is keyed by its error (an order
//    preserving transformation of the float bits) and its triangle
//    index, the rank cut lowest keys are selected with an MSB first
//    radix descent (the exact prefix std::nth_element would
//    partition) and sorted by ascending error. The cut of the first
//    generation follows the target; a generation started by a
//    recalibration takes the cut measured on the stalled one.
//
// 4. Deferral: the candidates whose endpoint star spans several
//    regions of a grid over the bounding box are put aside for a
//    second wave of the same iteration. The cut is geometric
//    (principle 3): it disconnects the conflict graph at the region
//    seams, so the closures of the main wave stay small. The region
//    grid is rebuilt from the current bounding box at every
//    deferral (the box shrinks as the extreme vertices collapse)
//    and the cell arithmetic is pinned by volatile intermediates,
//    so no compilation context can shift a borderline vertex to the
//    neighboring cell. On the drain the test walks the two endpoint
//    stars directly instead of building the per vertex region map.
//
// 5. Closure computation: the conflict graph of the kept candidates
//    is partitioned into connected components by a lock free
//    Union-Find (GroupByEquivalence). On the drain the relations
//    come from star walks of the candidate bearing vertices (a
//    triangle links two of them only from the star of both) instead
//    of a triangle sweep, and the candidate vertex map is a
//    persistent sparse member (the ranks match the global machinery
//    exactly, so the two paths agree).
//    The closure scatter (the candidates gathered into the lists
//    of their closures, in the ascending greedy order) runs with
//    the fixed chunk boundary pattern: the chunks count into
//    their own histograms, the per closure cross chunk prefix
//    carves the disjoint slot ranges, and the chunks scatter
//    there - the ascending order of the serial scatter by
//    construction, without any atomic (the small drain
//    batches fall back to one chunk, the serial scatter itself).
//
// 6. Collapse (parallel, one closure per task): a closure walks its
//    candidates in the sorted order; each collapse deletes the
//    triangles around its edge, moves the surviving vertices to the
//    recorded collapse point, updates the errors of the neighboring
//    triangles and appends their references to the per thread tail.
//    The closures own disjoint triangle sets: nothing is shared, no
//    lock is needed. The reduce joins chain the per body tails, the
//    moved vertex lists and the record invalidation lists of the
//    split bodies (a join that keeps only the sibling's own block
//    loses everything below it in the tree), and the wave merge
//    carries the accumulated blocks into the reference base.
//
// 7. End game: the second wave processes the deferred seam candidates
//    right after the region confined closures of every iteration, so
//    nothing eligible is ever stranded (a re-deferred strip would
//    freeze at its initial density and stay visible along the region
//    grid). The loop stops when the target triangle count is
//    reached, or when the mesh has no collapse left at any error
//    (the whole candidate pool was kept and nothing collapsed). The
//    drain of a generation also ends on its own mesh dependent halt:
//    when the kept batch has fallen below one ten thousandth of the
//    generation's first batch (the one whose error rank defined the
//    threshold E), the remaining iterations would chase an
//    insignificant share of the mesh at the full cost of one (the
//    halt can not fire when the first batch is small - one ten
//    thousandth of it is below one candidate - so it only engages
//    where the tail is expensive, the large meshes). A drain that
//    ends above the target does not end the run: a new generation
//    starts with a higher threshold, its rank cut recalibrated from
//    the cascade the stalled generation measured (its deletions per
//    candidate of its first batch) so the batch covers the remaining
//    work, and the run converges on the target from above (the
//    recalibrated cut doubles when the stalled generation measured
//    no cascade at all, a bounded search for the collapsible band).
//    The export then fuses the final compaction with the mesh
//    construction: the surviving triangles and vertices are gathered
//    straight into the output buffers (no compacted intermediate
//    state, no export copy, and the internal only fields are not
//    compacted at all - nothing reads them after the loop).
//
// Shape-level mode (SimplifyShape2::ApplyToShape, the only driver of this
// engine): a Shape can have several submeshes, and the error threshold E
// must be THE SAME for every one of them - a per-submesh count target
// would stop each submesh at its own error E_i and leave a visibly
// heterogeneous granularity (flat submeshes refined far below the error
// of the detailed ones). The run therefore works on the MERGED candidate
// error pool of all the submeshes: each generation surveys the pool of
// every submesh (InitRun + SurveyErrorKeys, parallel over the submeshes),
// merges and sorts the error words into one global pool, and takes ONE
// global rank cut whose error rank defines E; every submesh then drains
// at that same fixed E (DrainAtError) until homogeneous at E. The target
// property is a GLOBAL triangle budget over the whole shape, used only
// to calibrate the cut (same 0.55 amplification guess, same
// recalibration-on-stall), not a per-submesh count. This is well defined
// because the frozen points (shared by several submeshes, cardinality >=
// 2 over the canonical buffer) are never removed and never move: an edge
// removing a frozen point is rejected, and an edge collapsing INTO a frozen
// point has its collapse point forced to the frozen point's exact position
// (choice 0), so the per-submesh engines stay geometrically independent and a
// shared E changes nothing to their conflict machinery. The submesh islands
// come from the per-loop uv+normal signatures (compute_submeshes_c), so their
// seams - e.g. under the ears and the chin of a Blender monkey - are exactly
// where the frozen points cluster; letting the seam edges weld INTO the
// frozen points removes the fine grain bands those seams would otherwise
// leave along themselves. For the same reason, preserveBorder runs on the
// REAL shape borders (an edge used by one triangle only across all the
// submeshes of the shape - a hole), not on the per-view border flags, which
// would also mark the island seams and block their adjacent triangles.

namespace {

using namespace luxrays;
using namespace slg;

// SymmetricMatrix for quadric error metrics
// The 4x4 symmetric matrix has 10 unique elements:
// [0] = m11, [1] = m12, [2] = m13, [3] = m14,
// [4] = m22, [5] = m23, [6] = m24,
// [7] = m33, [8] = m34,
// [9] = m44

class SymmetricMatrix {
public:
	// Storage: 10 unique elements of symmetric 4x4 matrix
	std::array<float, 10> m;

	// Default constructor - initialize to zero
	SymmetricMatrix() {
		for (size_t i = 0; i < 10; ++i) {
			m[i] = 0.0f;
		}
	}

	// Constructor with scalar value
	explicit SymmetricMatrix(const float c) {
		for (size_t i = 0; i < 10; ++i) {
			m[i] = c;
		}
	}

	// Constructor with all 10 elements
	SymmetricMatrix(
			const float m11, const float m12, const float m13, const float m14,
			const float m22, const float m23, const float m24,
			const float m33, const float m34,
			const float m44) {
		m[0] = m11;
		m[1] = m12;
		m[2] = m13;
		m[3] = m14;
		m[4] = m22;
		m[5] = m23;
		m[6] = m24;
		m[7] = m33;
		m[8] = m34;
		m[9] = m44;
	}

	// Make plane from normal (a,b,c) and distance d: ax+by+cz+d=0
	// This creates the outer product matrix: [a;b;c;d] * [a b c d]
	// For a symmetric matrix, we only store the upper triangular part
	SymmetricMatrix(const float a, const float b, const float c, const float d) {
		// Loop form so the 10 float products are SIMD vectorized by the
		// compiler, like the addition below: the two factors of every
		// element are built as small arrays and multiplied element-wise.
		// This is typically called once per triangle during initialization,
		// not in the hot path.
		std::array<float, 10> m0{a, a, a, a, b, b, b, c, c, d};
		std::array<float, 10> m1{a, b, c, d, b, c, d, c, d, d};
		for (size_t i = 0; i < 10; ++i) {
			m[i] = m0[i] * m1[i];
		}
	}

	// Accessor for element
	float operator[](int c) const {
		return m[c];
	}

	// Element accessor for non-const
	float& operator[](int c) {
		return m[c];
	}

	// Addition (loop form so the 10 float additions are SIMD vectorized
	// by the compiler: 2x 128-bit + 1x 64-bit packed adds)
	const SymmetricMatrix operator+(const SymmetricMatrix &n) const {
		SymmetricMatrix r;
		for (size_t i = 0; i < 10; ++i)
			r.m[i] = m[i] + n.m[i];
		return r;
	}

	// In-place addition (loop form for the same SIMD vectorization)
	SymmetricMatrix& operator+=(const SymmetricMatrix& n) {
		for (size_t i = 0; i < 10; ++i)
			m[i] += n.m[i];

		return *this;
	}
};


// Cache-aligned vector for the buffers of the multithreaded parts that
// persist through a whole phase and are accessed repeatedly: the storage
// starts on a cache line boundary, so the buffers of different threads
// never share a cache line.
template<typename T>
using CacheAlignedVector = std::vector<T, tbb::cache_aligned_allocator<T>>;

// Vector with the TBB scalable allocator (tbbmalloc), for the short-lived
// buffers of the multithreaded parts that are allocated and freed at a
// high rate with no caching expected (per closure, per chunk): they are
// served from the per-thread caches of tbbmalloc instead of the shared
// heap.
template<typename T>
using ScalableVector = std::vector<T, tbb::scalable_allocator<T>>;


// Rotation of the triangle corner indices: the indices that follow and
// precede a corner, i.e. (i + 1) % 3 and (i + 2) % 3 for i in [0, 3),
// without the modulo arithmetic. The reference and candidate vertex
// indices are always in [0, 3) by construction (the references are
// created with tvertex in [0, 3) and the candidates carry the same
// values), so the lookups stay in bounds.
constexpr u_int TRI_NEXT[3] = { 1, 2, 0 };
constexpr u_int TRI_PREV[3] = { 2, 0, 1 };

// Target number of regions of the simplify boundary deferral (see
// Simplify::DeferBoundaryCandidates): enough regions to balance the
// closures across dozens of threads, at the cost of a thin deferred seam
constexpr size_t regionTarget = 64;
// Minimum number of kept candidates for the simplify boundary deferral:
// below it, the end game is faster without the deferral machinery (and
// behaves exactly like the serial algorithm)
constexpr size_t minKeptCandidates = 1024;

class Simplify {
public:
	Simplify(const ExtTriangleMesh &srcMesh) {
		const auto vertCount = srcMesh.GetTotalVertexCount();
		const auto triCount = srcMesh.GetTotalTriangleCount();

		// The source fields are read straight from the spans of the
		// mesh. The previous form constructed an intermediate Buffer
		// from each span - a full array copy through the span
		// constructor of Buffer (the accessors return spans, not
		// buffers) that only lived for the std::copy below. The
		// triangle corners are copied through the flat sub object
		// view: a Triangle is its three corner indices, so the flat
		// unsigned int view is already the interleaved layout of
		// triangleV
		const auto srcVerts = srcMesh.GetVertices();
		const auto srcTris = srcMesh.GetTrianglesAsInts();

		ResizeVertices(vertCount);
		std::copy(srcVerts.begin(), srcVerts.end(), vertexP.begin());

		if (srcMesh.HasNormals()) {
			const auto& srcNorms = srcMesh.GetNormals().GetObjects();
			std::copy(srcNorms.begin(), srcNorms.end(), vertexNorm.begin());

			hasNormals = true;
		} else
			hasNormals = false;

		if (srcMesh.HasUVs(0)) {
			const auto uvs = srcMesh.GetUVs(0);
			std::copy_n(uvs.get(), vertCount, vertexUV.begin());

			hasUVs = true;
		} else
			hasUVs = false;

		if (srcMesh.HasColors(0)) {
			const auto cols = srcMesh.GetColors(0);
			std::copy_n(cols.get(), vertCount, vertexCol.begin());

			hasColors = true;
		} else
			hasColors = false;

		if (srcMesh.HasAlphas(0)) {
			const auto alphas = srcMesh.GetAlphas(0);
			std::copy_n(alphas.get(), vertCount, vertexAlpha.begin());

			hasAlphas = true;
		} else
			hasAlphas = false;

		ResizeTriangles(triCount);
		for (size_t t = 0; t < triCount; ++t)
			std::copy_n(&srcTris[3*t], 3, &triangleFlip[t].v[0]);
		// The records start all stale: no triangle version can match a
		// vertex one before the first evaluation
		std::fill(triangleNV.begin(), triangleNV.end(), 0xffffffffu);
	}

	~Simplify() {
	}

	// Vertices that must be preserved (indexed like the source mesh's
	// vertices): a frozen point (shared by several submeshes) is never
	// removed nor moved. An edge whose removed endpoint is frozen is
	// rejected; an edge collapsing INTO a frozen point (the frozen point
	// is the surviving endpoint) is allowed, with the collapse point
	// forced to the frozen point's own position
	void SetFrozenVertices(const std::vector<char> &frozen) {
		if (frozen.size() != GetVertexCount())
			throw std::runtime_error("Simplify: frozen vertex mask size mismatch");
		vertexFrozen.assign(frozen.begin(), frozen.end());
	}

	// Replace the border flags computed by UpdateMesh(0) on this mesh ALONE
	// (which mark the island boundaries too) with the REAL shape borders: an
	// edge used by one triangle only across ALL the submeshes of the shape
	// (a hole in the shape). Island seams are used once per submesh but
	// twice in the shape - their points are frozen, i.e. interior - and
	// with preserveBorder they must not block the collapse of the
	// seam-adjacent triangles. Call after InitRun: the later iterations do
	// not recompute the border flags
	void OverrideBorderMask(const std::vector<char> &border) {
		if (border.size() != GetVertexCount())
			throw std::runtime_error("Simplify: border mask size mismatch");
		vertexBorder.assign(border.begin(), border.end());
	}

	// The export: the final compaction and the mesh construction are
	// fused. The surviving triangles and the surviving vertices are
	// gathered straight into the output buffers - there is no
	// compacted intermediate state and no export copy (the internal
	// arrays are not read anymore after the loop, so their own
	// compaction is skipped entirely). The compaction semantics are
	// the ones of the mesh update compaction: the triangle index
	// comes from the same parallel scan of the deleted flags, the
	// used vertices get their new ids from the same running count,
	// and the corner ids are remapped after the gather. The output is
	// bit identical to a compaction followed by a copy: the gathers
	// preserve the ascending source order
	// srcOfOutput (optional): srcOfOutput[newLocal] = source vertex index of
	// the output row, i.e. the inverse of the compaction map
	ShapeUPtr ExportExtMesh(std::vector<u_int> *srcOfOutput = nullptr) {
		const double exportStartTime = WallClockTime();

		const size_t triangleCount = GetTriangleCount();
		const size_t vertexCount = GetVertexCount();

		// Clear the used vertex flags
		tbb::parallel_for(size_t(0), vertexCount, [&](size_t i) {
			vertexTcount[i] = 0;
		});

		// The compaction index of the surviving triangles
		compactionScratch.index.resize(triangleCount);
		CompactionIndexScan indexScan(*this, compactionScratch.index);
		tbb::parallel_scan(tbb::blocked_range<size_t>(0, triangleCount, 16384),
				indexScan);
		const size_t dst = indexScan.getCount();

		// The triangle corners are gathered through the flat sub object
		// view of the buffer: a Triangle is its three corner indices,
		// so the flat unsigned int view is already the interleaved
		// layout of triangleV. The gather is out of place, so it runs
		// in parallel (the same pattern as GatherTriangleField)
		TriangleBuffer newTris(dst);
		std::span<u_int> flatTris = newTris.GetSubObjects();
		tbb::parallel_for(tbb::blocked_range<size_t>(0, dst, 16384),
				[&](const tbb::blocked_range<size_t> &r) {
					for (size_t d = r.begin(); d < r.end(); ++d) {
						const u_int s = compactionScratch.index[d];
						std::copy_n(&triangleFlip[s].v[0], 3, &flatTris[d * 3]);
					}
				});

		// Mark the used vertices: the corner ids are still the pre
		// remap ones
		tbb::parallel_for(size_t(0), dst, [&](size_t d) {
			auto triOffset = 3*d;
			vertexTcount[flatTris[triOffset + 0]] = 1;
			vertexTcount[flatTris[triOffset + 1]] = 1;
			vertexTcount[flatTris[triOffset + 2]] = 1;
		});

		// The new index of each used vertex (the running count of the
		// scan), written in its own tstart slot for the remap
		VertexIndexScan vertexIndexScan(*this);
		tbb::parallel_scan(tbb::blocked_range<size_t>(0, vertexCount, 16384),
				vertexIndexScan);
		const size_t vertexDst = vertexIndexScan.getCount();

		if (srcOfOutput) {
			srcOfOutput->assign(vertexDst, NULL_INDEX);
			for (size_t v = 0; v < vertexCount; ++v)
				if (vertexTcount[v])
					(*srcOfOutput)[vertexTstart[v]] = (u_int)v;
		}

		// The surviving vertices gathered straight into the output
		// buffers, one field at a time (the established compaction
		// pattern: the writes are disjoint, and one field per pass
		// keeps the streams cache friendly)
		VertexBuffer newVertices(vertexDst);
		GatherUsedVertices(vertexP, newVertices.GetObjects());

		NormalBuffer newNorms;
		if (hasNormals) {
			newNorms.Allocate(vertexDst);
			GatherUsedVertices(vertexNorm, newNorms.GetObjects());
		}

		ExtMeshProp<UV>::Layer newUVs = nullptr;
		if (hasUVs) {
			newUVs = std::make_shared<UV[]>(vertexDst);
			GatherUsedVertices(vertexUV, std::span<UV>(newUVs.get(), vertexDst));
		}

		ExtMeshProp<Spectrum>::Layer newCols = nullptr;
		if (hasColors) {
			newCols = std::make_shared<Spectrum[]>(vertexDst);
			GatherUsedVertices(vertexCol, std::span<Spectrum>(newCols.get(), vertexDst));
		}

		ExtMeshProp<float>::Layer newAlphas = nullptr;
		if (hasAlphas) {
			newAlphas = std::make_shared<float[]>(vertexDst);
			GatherUsedVertices(vertexAlpha, std::span<float>(newAlphas.get(), vertexDst));
		}

		// Remap the corner ids to the compacted vertices. The index
		// check of the debug build covers all the corners at once
		tbb::parallel_for(size_t(0), dst, [&](size_t d) {
			const size_t triOffset = 3*d;
			flatTris[triOffset + 0] = vertexTstart[flatTris[triOffset + 0]];
			flatTris[triOffset + 1] = vertexTstart[flatTris[triOffset + 1]];
			flatTris[triOffset + 2] = vertexTstart[flatTris[triOffset + 2]];
		});
		assert(std::all_of(flatTris.begin(), flatTris.end(),
				[&](const u_int v) { return v < vertexDst; }));

		SDL_LOG("Simplify: Mesh compacted and exported in "
			<< (boost::format("%.3f") % (WallClockTime() - exportStartTime)) << "secs");

		auto shape = std::make_unique<Shape>("simplify", std::move(newVertices));
		auto mesh = std::make_unique<ExtTriangleMesh>(
			*shape,
			std::move(newTris),
			std::move(newNorms),
			newUVs,
			newCols,
			newAlphas
		);
		shape->AddSubmesh(std::move(mesh));
		return shape;
	}

	// --- Shape-level mode: one GLOBAL error threshold E shared by all the
	// submeshes of a Shape (driven by SimplifyShape2::ApplyToShape) ------
	//
	// The selection stays error driven and organized in generations, but
	// the rank cut of a generation is taken ONCE over the MERGED candidate
	// error pool of ALL the submeshes (see ApplyToShape), so the threshold
	// E is the SAME for every submesh: the granularity of the result is
	// error-homogeneous over the whole shape, instead of count-homogeneous
	// per submesh. The frozen points (shared by several submeshes) are
	// never collapse endpoints and never move, so the per-submesh engines
	// stay geometrically independent and a shared E is well defined.
	// Each generation then drains every submesh at that fixed E until the
	// mesh is homogeneous at E (no collapse cheaper than E remains).

	// Initialize the run state (quadrics, corner errors, border flags)
	// without collapsing anything
	void InitRun(CameraConstPtr scnCamera, const float screenSize, const bool border) {
		preserveBorder = border;
		camera = scnCamera;
		edgeScreenSize = screenSize;

		// Init (the byte fill lowers to memset, like the assigns below)
		triangleDeleted.assign(GetTriangleCount(), false);

		// Init the screen projection cache (used by UpdateTriangleError when
		// edgeScreenSize > 0)
		vertexScreenX.assign(GetVertexCount(), 0.f);
		vertexScreenY.assign(GetVertexCount(), 0.f);
		vertexScreenValid.assign(GetVertexCount(), false);
		vertexScreenVisible.assign(GetVertexCount(), false);

		deletedTriangles = 0;
		runIteration = 0;
		++invalidationGen;
		PrecomputeScreenProjections();
		UpdateMesh(0);
		// The live triangle count of the run: the deferred compactions
		// leave the deleted triangles in the arrays (skipped by the
		// passes through their flags), so the array count still
		// carries them and the live estimate subtracts them
		runStartTriangleCount = GetTriangleCount() - uncompactedDeletions;
		runTotalDeletedTriangles = 0;
	}

	// The sorted error words of the whole CURRENT candidate pool (the
	// collect at an infinite threshold). The full evaluation path is
	// forced: the incremental cache is dropped first, its kept list is
	// filtered at the previous threshold and would hide the candidates
	// above it
	std::vector<std::uint32_t> SurveyErrorKeys() {
		++invalidationGen;
		++runIteration;
		PrecomputeScreenProjections();
		UpdateMesh(runIteration);
		evalCacheActive = false;
		// Force the full re-evaluation: the neighborhood version check of
		// the evaluation would otherwise skip the records whose corners did
		// not change since the last evaluation (or since the init), and the
		// survey must see the WHOLE current pool, not the maintained
		// records. The ctor's 0xffffffff marker can never match a vertex
		// version counter
		std::fill(triangleNV.begin(), triangleNV.end(), 0xffffffffu);
		ScalableVector<u_int> touchedTriangles = EvaluateCandidates();
		CollectedCandidates collected = CollectCandidates(touchedTriangles, true, 0.f);
		std::vector<std::uint32_t> keys(collected.keys.size());
		tbb::parallel_for(size_t(0), keys.size(), [&](size_t k) {
			keys[k] = static_cast<std::uint32_t>(collected.keys[k].key >> 32);
		});
		tbb::parallel_sort(keys.begin(), keys.end());
		return keys;
	}

	// One drain at a fixed error threshold E: every iteration selects
	// everything at or below E (the fold of the collect, no rank cut)
	// and collapses it, until the mesh is homogeneous at E (an iteration
	// that deletes nothing, or an empty kept batch). Returns the
	// deletions of the drain
	size_t DrainAtError(const float errorThreshold) {
		GenerationState gen;
		gen.startTriangleCount = runStartTriangleCount;
		gen.errorThreshold = errorThreshold;
		gen.totalDeletedTriangles = runTotalDeletedTriangles;
		size_t drainDeleted = 0;
		size_t initialKept = 0;
		for (;;) {
			// A submesh is never drained to zero triangles (the old
			// count-target mode had the same floor of one triangle per
			// mesh): the export can not build an empty mesh
			if (GetLiveTriangleCount() <= 1)
				break;
			++invalidationGen;
			++runIteration;
			PrecomputeScreenProjections();
			UpdateMesh(runIteration);

			ScalableVector<u_int> touchedTriangles = EvaluateCandidates();
			CollectedCandidates collected = CollectCandidates(
					touchedTriangles, false, errorThreshold);
			SelectedCandidates selected = SelectCandidates(gen, std::move(collected), false);
			if (initialKept == 0)
				initialKept = selected.keptCount;
			// The mesh dependent halt of the drain: the kept batch has
			// fallen below one ten thousandth of the first one - the
			// remaining iterations would delete an insignificant share
			// of the mesh at the full cost of one
			if (selected.keptCount > 0 &&
					selected.keptCount < initialKept / 10000) {
				SDL_LOG("Simplify: The kept batch (" << selected.keptCount
					<< ") has fallen below one ten thousandth of the initial one ("
					<< initialKept << ") - stopping the drain");
				break;
			}
			if (selected.keptCount == 0)
				break;  // homogeneous at E: nothing cheaper remains

			ScalableVector<SimplifyRef> stripCandidates;
			DeferBoundaryCandidates(selected.candidates, stripCandidates);
			const u_int iterationDeletedTriangles =
					CollapseCandidateWaves(selected.candidates, stripCandidates);
			drainDeleted += iterationDeletedTriangles;
			runTotalDeletedTriangles += iterationDeletedTriangles;
			gen.totalDeletedTriangles = runTotalDeletedTriangles;
			if (iterationDeletedTriangles == 0)
				break;
		}
		SDL_LOG("Simplify: Drain at E=" << (boost::format("%.6g") % errorThreshold)
			<< " deleted " << drainDeleted << " triangles, "
			<< GetLiveTriangleCount() << " of " << runStartTriangleCount << " left");
		return drainDeleted;
	}

	// The live triangle count of the current state
	size_t GetLiveTriangleCount() const {
		return runStartTriangleCount - runTotalDeletedTriangles;
	}

	// The inverse of the order preserving transformation of ErrorKeyOf
	static float ErrorKeyToFloat(const std::uint32_t key) {
		const std::uint32_t bits = (key & 0x80000000u) ? (key ^ 0x80000000u) : ~key;
		return std::bit_cast<float>(bits);
	}

private:

	struct SimplifyRef {
		u_int tid, tvertex;
	};

	// Sort key of a SimplifyRef candidate: the 32-bit order-preserving
	// transformation of the collapse error in the high word and the
	// scrambled triangle index in the low word (an odd multiplier
	// bijection of [0, 2^32)). Every triangle contributes at most one
	// candidate, so the key is a strict total order over distinct
	// candidates: the comparison is a single u64 test (no error array
	// access in the comparator, no tie-break branches) and the sorted
	// sequence is independent of the sort algorithm and of the thread
	// scheduling. The scramble keeps the keys unique but orders the
	// candidates with exactly equal errors (the flat regions)
	// uniformly over the mesh instead of in storage order: the
	// selection boundary used to leave storage aligned bands
	struct CandidateKey {
		std::uint64_t key;
		SimplifyRef ref;
	};

	// The state carried across the iterations of a drain (DrainAtError):
	// the run totals and the threshold of the drain. The step methods
	// read and write it
	struct GenerationState {
		// The live triangle count of the run: the deferred
		// compactions leave the deleted triangles in the arrays
		// (skipped by the passes through their flags), so the
		// array count still carries them and the live estimate
		// subtracts them
		size_t startTriangleCount;
		// The deletions of the whole run, of all the generations
		u_int totalDeletedTriangles = 0;
		// E, the error threshold of the current generation: the
		// rank cut of its first iteration sets it and its drain
		// collapses everything below it
		float errorThreshold = 0.f;
		// The kept count of the first iteration of the current
		// generation: the reference of the mesh dependent drain
		// halt
		size_t initialKeptCandidateCount = 0;
		// The rank cut of the first iteration of the generation,
		// recalibrated from the cascade the previous one measures
		float generationCandidatePercent = 0.f;
		// The bookkeeping of the current generation, for the
		// recalibration of the next one: the size of the first
		// batch (the one that set the threshold) and the
		// deletions of its drain
		size_t generationFirstBatchCount = 0;
		size_t generationDeletedTriangles = 0;
		// The candidate pool of the last collect: the denominator
		// of the recalibrated cut (the rank is a share of the
		// pool of the generation's first iteration)
		size_t lastCandidatePoolCount = 0;
		// True while the current iteration is the first one of
		// its generation: the iteration materializes every
		// candidate and takes the rank cut that defines the new
		// threshold
		bool generationStart = true;
	};

	// The collect output: the packed keys of the candidates below
	// the drain threshold (the sort input of the selection), the
	// whole candidate count of the log and of the rank cut, and
	// the threshold in the error word domain (the activation of
	// the evaluation cache filters the kept list rebuild on it)
	struct CollectedCandidates {
		ScalableVector<CandidateKey> keys;
		size_t poolCount;
		std::uint32_t thresholdErrorKey;
	};
	// The selection output: the selected references sorted by
	// ascending error (the input of the deferral and of the
	// closures) and the kept count (the reference of the drain
	// halt)
	struct SelectedCandidates {
		ScalableVector<SimplifyRef> candidates;
		size_t keptCount;
	};

	// Precompute the screen space projections (when enabled): the
	// parallel phases of the iteration then never lazily write the caches.
	// Closures can share (read only) vertices, so the lazy cache
	// writes would otherwise race between closures on the shared
	// entries (the vertex projections are deterministic, but the
	// writes must not happen concurrently anyway). The vertices
	// moved by the collapses still have their cache invalidated
	// and lazily recomputed, but only within a single closure
	// (their triangles all belong to the collapsing closure).
	//
	// It runs before the mesh update because the parallel edge
	// error initialization of UpdateMesh reads the projections:
	// nothing moves the vertices in between, so the values are
	// the same
	//
	// The recompute touches exactly the vertices moved by the
	// previous collapse phase: the welds are the only
	// invalidations of the cache, and the merges of the phase
	// recorded their list. The first iteration finds the list
	// empty and computes the whole mesh, which starts fully
	// invalid
	void PrecomputeScreenProjections() {
		ScalableVector<u_int> movedVertices;
		movedVertices.swap(phaseMovedVertices);
		if (edgeScreenSize > 0.f) {
			if (!movedVertices.empty()) {
				tbb::parallel_for(size_t(0), movedVertices.size(), [&](size_t i) {
					float x, y;
					GetScreenPosition(movedVertices[i], &x, &y);
				});
			} else {
				tbb::parallel_for(size_t(0), GetVertexCount(), [this](size_t i) {
					float x, y;
					GetScreenPosition(i, &x, &y);
				});
			}
		}
	}

	// Order-preserving transformation of the collapse error to
	// an unsigned integer: the IEEE-754 bit pattern is monotonic
	// for the non-negative floats and reversed for the negative
	// ones, so the sign bit is set for the former and the whole
	// word is flipped for the latter
	std::uint32_t ErrorKeyOf(const size_t i, const u_int tvertex) const {
		const std::uint32_t errorBits = std::bit_cast<std::uint32_t>(triangleErr[3*i + tvertex]);
		return (errorBits & 0x80000000u) ?
			~errorBits : (errorBits | 0x80000000u);
	}

	// The candidate evaluation of notice step 2 (parallel, one
	// slot per triangle): every triangle records the corner with
	// the lowest collapse error, screened by the border rules and
	// the two flip tests. On the drain (the evaluation cache
	// active) the pass is incremental: only the triangles touched
	// by the previous collapse phase are re-evaluated, and the
	// found count of the log carries the difference of their
	// outcomes. Returns the deduplicated touched list: the kept
	// candidate list maintenance of the collect reads it too
	ScalableVector<u_int> EvaluateCandidates() {
		// An empty collapse context: the candidate building only reads
		// the global baseline references (no tail)
		CollapseContext candidateCtx;

		// Evaluate the candidates in parallel: the loop is read-only
		// (CalculateCollapseError and Flipped are const) and each triangle
		// writes only its own slot. The candidate and its validity are
		// the member records: they survive the iteration, cleared by the
		// collapses on every changed input (see UpdateTriangles) and
		// moved by the compaction with the triangle
		// The evaluation of one triangle: reads only its inputs (the
		// errors, the positions, the flip test stars) and writes only
		// its own record. A triangle deleted by a deferred compaction
		// is never evaluated (its record stays stale, the collection
		// skips it through the same flag)
		const auto evaluateTriangle = [this, &candidateCtx](const size_t i) {
			// Look for the (valid) triangle vertex with the minimum error
			u_int minErrorIndex = NULL_INDEX;
			float minError = std::numeric_limits<float>::infinity();
			const size_t triOffset = 3*i;
			const auto &triFlip = triangleFlip[i];
			for (size_t j = 0; j < 3; ++j) {
			const u_int i0 = triFlip.v[j];
			const u_int i1 = triFlip.v[TRI_NEXT[j]];

				// Border check
				if (preserveBorder) {
					if (vertexBorder[i0] && vertexBorder[i1])
						continue;
				} else {
					if (vertexBorder[i0] != vertexBorder[i1])
						continue;
				}

				// Frozen check: an edge whose REMOVED endpoint (i1) is
				// frozen (a point shared by several submeshes) is never a
				// collapse candidate - removing the shared point would
				// tear the seam. An edge whose SURVIVING endpoint (i0) is
				// frozen is allowed: the collapse point is forced to the
				// frozen point's own position below, so it never moves
				if (!vertexFrozen.empty() && vertexFrozen[i1])
					continue;

				// A corner that can not improve the current minimum
				// can never be recorded: this is the exact negation of
				// the original update test (and not >=, so that a NaN
				// error still never updates, exactly like before) and
				// the point reconstruction and screening below have
				// no side effect, so skipping them for a corner that
				// can not win changes nothing
				if (!(triangleErr[triOffset + j] < minError))
					continue;

				// Reconstruct the collapse point from the choice
				// recorded with the error by the last error update:
				// the update evaluated the same error on the same
				// vertex state (nothing moves the vertices between
				// the error updates and the candidate evaluation),
				// so this is exactly the point the error evaluation
				// would compute again
				//
				// The border edges are a special case: with
				// preserveBorder, an edge with a single border
				// endpoint (the border check above has rejected the
				// border-border pairs) always collapses to the
				// border endpoint, whatever the quadric says. The
				// recorded choice is not used for them: at the
				// initialization pass the border flags are not
				// computed yet, so the recorded choices of the
				// border edges come from the general minimum error
				// path
				Point p;
				if (!vertexFrozen.empty() && vertexFrozen[i0] && !vertexFrozen[i1])
					// Collapse into the frozen point: it never moves
					p = vertexP[i0];
				else if (preserveBorder && (vertexBorder[i0] != vertexBorder[i1]))
					p = vertexBorder[i0] ? vertexP[i0] : vertexP[i1];
				else {
					const unsigned int choice = (triangleErrChoice[i] >> (2*j)) & 3;
					if (choice == 2)
						p = (vertexP[i0] + vertexP[i1]) / 2;
					else
						p = (choice == 1) ? vertexP[i1] : vertexP[i0];
				}

				// Don't remove if flipped
				if (Flipped(p, i0, i1, candidateCtx))
					continue;
				if (Flipped(p, i1, i0, candidateCtx))
					continue;

				minErrorIndex = j;
				minError = triangleErr[triOffset + j];
			}

			candidateVertexIndex[i] = minErrorIndex;
			if (evalCacheActive)
				candidateValid[i] = 1;
			// Capture the corner neighborhood versions: the record is
			// valid while they all match (the evaluation is a pure function
			// of the corner stars)
			triangleNV[triOffset + 0] = vertexNV[triFlip.v[0]].load(std::memory_order_relaxed);
			triangleNV[triOffset + 1] = vertexNV[triFlip.v[1]].load(std::memory_order_relaxed);
			triangleNV[triOffset + 2] = vertexNV[triFlip.v[2]].load(std::memory_order_relaxed);
		};

		// The touched triangles of the previous collapse phase (the
		// welds are the only changes of the records, so recomputing
		// exactly those reproduces the full evaluation). The list is
		// returned to the caller: the kept candidate list
		// maintenance of the collect reads it
		ScalableVector<u_int> touchedTriangles;
		if (evalCacheActive) {
			touchedTriangles.swap(phaseTouchedTriangles);

			// Sorted and deduplicated (a triangle is recorded once
			// per invalidated star). The star of a vertex is the fan
			// of the triangles sharing it, what the vertex ->
			// triangles references list holds: the star of v below
			// is {t0, t1, t2, t3}
			//
			//         a--------b
			//         | \ t0 / |
			//         |  \ /   |
			//         | t3 v t1 |
			//         |  / \   |
			//         | / t2 \ |
			//         d--------c
			//
			// A triangle belongs to the three stars of its corners
			// (t0 above belongs to the stars of a, b and v), so a
			// collapse phase records it once per invalidated star
			// and the dedup below drops the repeats. The list
			// reaches hundreds of thousands of entries in the
			// drain iterations, so the sort is parallel (the
			// sorted result is the same: the values are unique
			// after the dedup and their order is fully determined)
			tbb::parallel_sort(touchedTriangles.begin(), touchedTriangles.end());
			touchedTriangles.erase(
					std::unique(touchedTriangles.begin(), touchedTriangles.end()),
					touchedTriangles.end());

			// The found count of the log carries the difference of
			// the outcomes: the previous contribution of each
			// touched triangle leaves it (its old record, whatever
			// happened to the triangle since) and the new outcome
			// re-enters it (a triangle deleted by the phase carries
			// nothing). The two counts and the re-evaluation are one
			// parallel reduce: the list is deduplicated, so every
			// entry is processed by exactly one body and its
			// before/after reads see exactly the values the serial
			// passes saw (the sums are plain integer additions, so
			// they are exact whatever the scheduling)
			const auto evalCounts = tbb::parallel_reduce(
					tbb::blocked_range<size_t>(0, touchedTriangles.size()),
					std::pair<size_t, size_t>(0, 0),
					[&](const tbb::blocked_range<size_t> &r,
							std::pair<size_t, size_t> acc) {
						for (size_t k = r.begin(); k < r.end(); ++k) {
							const size_t i = touchedTriangles[k];

							acc.first += (candidateVertexIndex[i] != NULL_INDEX);

							if (triangleDeleted[i])
								continue;

							evaluateTriangle(i);

							acc.second += (candidateVertexIndex[i] != NULL_INDEX);
						}
						return acc;
					},
					[](const std::pair<size_t, size_t> &a,
							const std::pair<size_t, size_t> &b) {
						return std::pair<size_t, size_t>(a.first + b.first,
								a.second + b.second);
					});
			foundCandidateCount += size_t(std::ptrdiff_t(evalCounts.second) -
					std::ptrdiff_t(evalCounts.first));
		} else {
			// The full mesh evaluation (the cache is inactive: the
			// records are not read)
			tbb::parallel_for(size_t(0), GetTriangleCount(),
				[&](size_t i) {
					if (triangleDeleted[i])
						return;
					// Skip the records whose corner neighborhoods did not
					// change since their evaluation: the record is a pure
					// function of the corner stars, and the neighborhood
					// versions cover all their inputs
					{
						const auto &v = triangleFlip[i].v;
						const size_t nvOffset = 3 * i;
						if ((triangleNV[nvOffset + 0] == vertexNV[v[0]].load(std::memory_order_relaxed)) &&
								(triangleNV[nvOffset + 1] == vertexNV[v[1]].load(std::memory_order_relaxed)) &&
								(triangleNV[nvOffset + 2] == vertexNV[v[2]].load(std::memory_order_relaxed)))
							return;
					}
					evaluateTriangle(i);
			});
		}
		return touchedTriangles;
	}

	// The candidate collect of notice step 2: the candidates
	// below the drain threshold are packed with their sort key,
	// chunked out of place. On the drain the collect maintains
	// the kept candidate list (the survivors and the re-entries,
	// merged linearly) and reads it instead of scanning the mesh.
	// Returns the keys, the whole candidate count of the log and
	// of the recalibrated rank cut, and the threshold in the
	// error word domain (the activation of the evaluation cache
	// filters the kept list rebuild on it)
	CollectedCandidates CollectCandidates(const ScalableVector<u_int> &touchedTriangles,
			const bool generationFirstIteration, const float errorThreshold) {
		// Collect the candidates with their sort key, chunked out of
		// place: the chunks count their candidates, the offsets are
		// the prefix of the counts and each chunk fills its own slot
		// range (disjoint, no atomic). The chunk boundaries depend
		// only on the triangle count, so the candidate order (the
		// ascending triangle index) is the one of the serial gather
		// and the outcome is deterministic
		//
		// From the second iteration on the pass folds the selection
		// of the drain: the threshold lives in the error word of the
		// packed key (the threshold word carries the largest possible
		// tie key, so a key can only fall below it through the error
		// word alone), the chunks filter on that word and only the
		// kept candidates are ever materialized. The full candidate
		// array and the out of place threshold compaction disappear,
		// while the whole count still reaches the log through the
		// chunk counters
		ScalableVector<CandidateKey> candidateKeys;
		size_t totalCandidateCount;
		// The selection threshold of the drain in the error word
		// domain: infinite at the first iteration of a generation
		// (every error key is below it, so every candidate is
		// materialized and the rank cut of SelectCandidates does
		// the selection)
		std::uint32_t thresholdErrorKey = 0xffffffffu;
		if (!generationFirstIteration) {
			const std::uint32_t errorBits = std::bit_cast<std::uint32_t>(errorThreshold);
			thresholdErrorKey = (errorBits & 0x80000000u) ?
					~errorBits : (errorBits | 0x80000000u);
		}

		if (evalCacheActive) {
			// The maintenance of the kept candidate list: the touched
			// triangles leave the list (their outcomes may have changed)
			// and re-enter when their new records carry a candidate at
			// or below the threshold, the deleted triangles drop. Both
			// filters run over ascending sources (the list is kept
			// ascending, and the touched list is sorted and its filter
			// preserves the order), so the two gathers come out sorted
			// and the new list is their merge - a linear pass, no sort
			// (the previous form concatenated and sorted the whole list,
			// a serial O(n log n) sort of up to several million entries
			// in every drain iteration, plus a serial filter walk and a
			// serial key build). The result is the same sorted union, so
			// the order the chunks of the full collect emit is preserved
			// and the keys stay identical

			const auto isSurvivor = [&](const size_t i) {
				const u_int t = candidateKeptList[i];
				return !triangleDeleted[t] &&
						!std::binary_search(touchedTriangles.begin(), touchedTriangles.end(), t);
			};
			keptListScratch.resize(candidateKeptList.size());
			PredicateGatherScan survivorScan(candidateKeptList, keptListScratch, isSurvivor);
			tbb::parallel_scan(tbb::blocked_range<size_t>(0, candidateKeptList.size(), 16384),
					survivorScan);
			const size_t survivorCount = survivorScan.getCount();

			const auto reenters = [&](const size_t i) {
				const u_int t = touchedTriangles[i];
				if (triangleDeleted[t])
					return false;
				const u_int tvertex = candidateVertexIndex[t];
				if (tvertex == NULL_INDEX)
					return false;
				return ErrorKeyOf(t, tvertex) <= thresholdErrorKey;
			};
			ScalableVector<u_int> reentered(touchedTriangles.size());
			PredicateGatherScan reentryScan(touchedTriangles, reentered, reenters);
			tbb::parallel_scan(tbb::blocked_range<size_t>(0, touchedTriangles.size(), 16384),
					reentryScan);
			const size_t reenteredCount = reentryScan.getCount();

			candidateKeptList.resize(survivorCount + reenteredCount);
			std::merge(keptListScratch.begin(), keptListScratch.begin() + survivorCount,
					reentered.begin(), reentered.begin() + reenteredCount,
					candidateKeptList.begin());

			// The collect: the keys of the kept list (the same key
			// building as the chunks of the full collect), one disjoint
			// write per entry (the resize pays a zero initialization
			// pass, but the parallel writes win against the previous
			// serial push backs)
			candidateKeys.resize(candidateKeptList.size());
			tbb::parallel_for(size_t(0), candidateKeptList.size(), [&](const size_t k) {
				const u_int i = candidateKeptList[k];
				const u_int tvertex = candidateVertexIndex[i];
				const std::uint32_t errorKey = ErrorKeyOf(i, tvertex);
				const std::uint32_t tieKey = u_int(i) * 0x9E3779B1u;
				candidateKeys[k] = CandidateKey{
						(static_cast<std::uint64_t>(errorKey) << 32) | tieKey,
						SimplifyRef{ u_int(i), tvertex } };
			});
			totalCandidateCount = foundCandidateCount;
		} else {
				const size_t triangleCount = GetTriangleCount();
				// The chunk size of the collect. The value is
				// insensitive in the measured range (1024 to 65536,
				// the interleaved A/B of the extremes is flat within
				// noise), but it must stay a fixed compile time
				// constant: the count and fill passes below share
				// these boundaries (the fill writes the disjoint
				// slot ranges precomputed from the per chunk counts),
				// and the adaptive splitting of TBB is per invocation
				// and run dependent, so it can not supply them. 2^14
				// keeps the unit count in the thousands on the biggest
				// meshes and in the tens on the smallest production
				// ones
				constexpr size_t chunkSize = 16384;
				const size_t chunkCount = (triangleCount + chunkSize - 1) / chunkSize;

				// Count per chunk: every candidate, and the ones the
				// threshold keeps (the fill reads the same records, so
				// the two passes see the same mesh)
				ScalableVector<size_t> chunkAllCounts(chunkCount, 0);
				ScalableVector<size_t> chunkKeptCounts(chunkCount, 0);
				tbb::parallel_for(size_t(0), chunkCount, [&](size_t c) {
					const size_t iBegin = c * chunkSize;
					const size_t iEnd = std::min(iBegin + chunkSize, triangleCount);

					size_t allCount = 0;
					size_t keptCount = 0;
					for (size_t i = iBegin; i < iEnd; ++i) {
						// A triangle deleted by a deferred compaction carries
						// no candidate: its stale record is skipped
						if (triangleDeleted[i])
							continue;

						const u_int tvertex = candidateVertexIndex[i];
						if (tvertex == NULL_INDEX)
							continue;

						++allCount;
						if (ErrorKeyOf(i, tvertex) <= thresholdErrorKey)
							++keptCount;
					}
					chunkAllCounts[c] = allCount;
					chunkKeptCounts[c] = keptCount;
				});

				// The chunk offsets (the prefix of the kept counts) and
				// the whole candidate count of the log, in one pass
				ScalableVector<size_t> chunkKeptOffsets(chunkCount);
				size_t keptTotal = 0;
				totalCandidateCount = 0;
				for (size_t c = 0; c < chunkCount; ++c) {
					chunkKeptOffsets[c] = keptTotal;
					keptTotal += chunkKeptCounts[c];
					totalCandidateCount += chunkAllCounts[c];
				}

				// Fill the disjoint chunk slot ranges
				candidateKeys.resize(keptTotal);
				tbb::parallel_for(size_t(0), chunkCount, [&](size_t c) {
					const size_t iBegin = c * chunkSize;
					const size_t iEnd = std::min(iBegin + chunkSize, triangleCount);

					size_t k = chunkKeptOffsets[c];
					for (size_t i = iBegin; i < iEnd; ++i) {
						if (triangleDeleted[i])
							continue;

						const u_int tvertex = candidateVertexIndex[i];
						if (tvertex == NULL_INDEX)
							continue;

						const std::uint32_t errorKey = ErrorKeyOf(i, tvertex);
						if (errorKey > thresholdErrorKey)
							continue;

						// The tie break of the equal errors: the triangle index
						// scrambled by an odd multiplier (a bijection of
						// [0, 2^32), the keys stay unique). The scramble spreads
						// the candidates with exactly equal errors (the flat
						// regions) uniformly over the mesh: with the raw index
						// they were selected in storage order, and the selection
						// boundary left storage aligned bands in the mesh
						const std::uint32_t tieKey = u_int(i) * 0x9E3779B1u;

						candidateKeys[k++] = CandidateKey{
							(static_cast<std::uint64_t>(errorKey) << 32) | tieKey,
							SimplifyRef{ u_int(i), tvertex } };
					}
				});
		}
		return { std::move(candidateKeys), totalCandidateCount, thresholdErrorKey };
	}
	// The selection of notice step 3: every candidate is keyed
	// by its error (an order preserving transformation of the
	// float bits) and its triangle index. The first iteration of
	// a generation takes the rank cut whose last key defines the
	// threshold E of the drain; the following iterations receive
	// only the below threshold candidates from the collect. The
	// evaluation cache activates here, when the kept batch falls
	// below one percent of the live mesh (the rebuild of the kept
	// list is the one time it scans the whole mesh). Returns the
	// selected references sorted by ascending error and the kept
	// count (the reference of the drain halt)
	SelectedCandidates SelectCandidates(GenerationState &gen,
			CollectedCandidates collected, const bool generationFirstIteration) {
		// Lambda to compare the candidates by sort key: a single u64
		// comparison, no error array access in the comparator and no
		// tie-break branches (see CandidateKey)
		const auto keyCompare = [](const CandidateKey &a, const CandidateKey &b) {
			return a.key < b.key;
		};

		// The selection of the first iteration of a generation is
		// a rank cut: the lowest N% candidates, whose error rank
		// defines the threshold E of the whole drain. The
		// following iterations select through the fold of the
		// collect instead (everything at or below E, the inclusive test:
		// an error equal to the threshold is kept)
		if (generationFirstIteration) {
			const u_int nPercentCount = std::max(1u,
					Floor2UInt(collected.poolCount * gen.generationCandidatePercent));
			if (collected.keys.size() > nPercentCount)
				SelectLowestKeys(collected.keys, nPercentCount);
		}
		// The kept count (the keys are released below, after the
		// extraction of the references)
		const size_t keptCandidateCount = collected.keys.size();

		// The production phase is over when the selected batch is
		// a negligible share of the live mesh: the touched set is
		// then small against the rescreening cost and the
		// evaluation cache pays (below one percent on the stress
		// scenes: the plane never crosses it, its drain reaches
		// the target with the batch still at six percent, Lucy
		// crosses it at iteration 16 and keeps it for the whole
		// tail)
		// (the generation's first iteration materializes below an
		// infinite threshold: a list built there would carry the
		// whole pool and its survivors would never leave it, so
		// the activation waits for the drain of the new
		// threshold)
		if (!evalCacheActive && !generationFirstIteration &&
				keptCandidateCount * 100 < gen.startTriangleCount - gen.totalDeletedTriangles) {
			evalCacheActive = true;

			// The kept candidate list of the incremental collect: the
			// below threshold records of the current evaluation (one
			// mesh pass, once - the list is maintained incrementally
			// from here on, and the compactions remap it). The found
			// count the list no longer sees starts from the full
			// collect of this iteration. The list is rebuilt from
			// scratch: a previous activation of an earlier
			// generation may have left its records behind (the
			// maintenance and the compaction remap rely on the
			// ascending, duplicate free order the rebuild emits)
			candidateKeptList.clear();
			for (size_t i = 0; i < GetTriangleCount(); ++i) {
				if (triangleDeleted[i])
					continue;

				const u_int tvertex = candidateVertexIndex[i];
				if (tvertex == NULL_INDEX)
					continue;

				if (ErrorKeyOf(i, tvertex) > collected.thresholdErrorKey)
					continue;

				candidateKeptList.push_back(u_int(i));
			}
			foundCandidateCount = collected.poolCount;

			SDL_LOG("Simplify: Evaluation cache active (the kept batch fell below one percent"
					" of the live triangles)");
		}
		// The reference of the mesh dependent drain halt: the
		// batch of the iteration that defined the error
		// threshold of the current generation
		if (generationFirstIteration)
			gen.initialKeptCandidateCount = keptCandidateCount;

		// Sort the kept candidates by error (ascending)
		tbb::parallel_sort(collected.keys.begin(), collected.keys.end(), keyCompare);

		// E, the error at the rank cut of the generation's first
		// iteration: the keys are sorted, so the last kept one
		// carries it. The inverse of the order preserving
		// transformation of the key building. The generation
		// bookkeeping of the recalibration starts here too: the
		// first batch that defined E, and the deletions of its
		// drain reset
		if (generationFirstIteration) {
			gen.generationFirstBatchCount = keptCandidateCount;
			gen.generationDeletedTriangles = 0;

			if (!collected.keys.empty()) {
				const std::uint32_t thresholdErrorKey =
						std::uint32_t(collected.keys.back().key >> 32);
				const std::uint32_t errorBits = (thresholdErrorKey & 0x80000000u) ?
						(thresholdErrorKey & 0x7fffffffu) : ~thresholdErrorKey;
				gen.errorThreshold = std::bit_cast<float>(errorBits);
			}
		}

		// Extract the sorted references for the downstream phases:
		// the keys are only needed by the sort. The extraction stays
		// serial: the parallel assign measured slower (the resize of
		// the destination pays a zero initialization pass of the whole
		// array, which costs about what the parallel copy saves)
		ScalableVector<SimplifyRef> allCandidates;
		allCandidates.reserve(collected.keys.size());
		for (const CandidateKey &candidateKey : collected.keys)
			allCandidates.push_back(candidateKey.ref);

		// Release the sort keys (several hundreds of MB in the first
		// iterations)
		ScalableVector<CandidateKey>().swap(collected.keys);

		SDL_LOG("Simplify: Kept the " << allCandidates.size() << " lowest error candidates (error < "
			<< (boost::format("%.3g") % gen.errorThreshold) << ")");

		return { std::move(allCandidates), keptCandidateCount };
	}

	// The collapse waves of notice steps 5 and 6: the closures of
	// the main batch are computed and processed in parallel, the
	// appended star segments of the wave are merged, then the
	// deferred region boundary strip runs alone (its closures
	// reconnect through the seams). Returns the triangles deleted
	// by the whole iteration
	u_int CollapseCandidateWaves(const ScalableVector<SimplifyRef> &allCandidates,
			const ScalableVector<SimplifyRef> &stripCandidates) {
		// Compute candidate closures for parallel processing
		double stepStartTime = WallClockTime();
		ScalableVector<ScalableVector<u_int>> candidateClosures = ComputeCandidateClosures(allCandidates);
		size_t maxClosureSize = 0;
		for (const auto& closure : candidateClosures)
			maxClosureSize = std::max(maxClosureSize, closure.size());
		SDL_LOG("Simplify: Computed " << candidateClosures.size() << " closures (max size "
			<< maxClosureSize << ") in "
			<< (boost::format("%.3f") % (WallClockTime() - stepStartTime)) << "secs");

		// Process closures in parallel using TBB parallel_reduce
		deletedTriangles = 0;
		stepStartTime = WallClockTime();
		ProcessClosuresParallel(candidateClosures, allCandidates);
		SDL_LOG("Simplify: Processed " << candidateClosures.size() << " closures in parallel in "
			<< (boost::format("%.3f") % (WallClockTime() - stepStartTime)) << "secs");

		// The deletions of the main wave: the strip wave below
		// adds the rest to the counter
		const u_int mainWaveDeletedTriangles = deletedTriangles;

		// Merge the appended star segments of the main wave
		// before the strip: the strip candidates' closures are
		// computed from walks over the reference base (see the
		// sparse path of ComputeCandidateClosures), and the
		// unmerged star segments of the main wave's bodies could
		// not be walked
		MergeRefAppends(mainWaveDeletedTriangles);

		// Note: the closures have disjoint triangle sets, so the global
		// triangle flags written by the collapses are race-free and need no
		// merge; only the deleted triangles counter is merged (and the
		// closure disjointness asserted) by applyResult.

		// Second wave: the deferred seam candidates of the
		// iteration, processed alone after the region confined
		// closures. Their conflict graph reconnects through the
		// seams (typically one big closure), so the wave is mostly
		// serial - but the strip is thin and the closures of the
		// main wave are complete, so nothing is shared with them.
		// The strip coarsens with the mesh instead of freezing at
		// its initial density
		if (!stripCandidates.empty()) {
			stepStartTime = WallClockTime();
			ScalableVector<ScalableVector<u_int>> stripClosures =
				ComputeCandidateClosures(stripCandidates);
			ProcessClosuresParallel(stripClosures, stripCandidates);
			SDL_LOG("Simplify: Processed the " << stripCandidates.size()
				<< " deferred region boundary candidates in "
				<< (boost::format("%.3f") % (WallClockTime() - stepStartTime)) << "secs");
		}

		const u_int iterationDeletedTriangles = deletedTriangles;

		// Merge the appended star segments of the strip wave (the
		// accounting is per wave: the main wave merge above
		// already carried its own deletions)
		MergeRefAppends(iterationDeletedTriangles - mainWaveDeletedTriangles);

		return iterationDeletedTriangles;
	}


	// Local working state for edge collapses.
	//
	// During the parallel processing of closures, each thread appends the new
	// references to its own tail (read through the global baseline, see
	// the segment loops) and counts its own deleted triangles, so that CollapseEdge
	// never mutates the shared reference list. The reference list is rebuilt
	// from scratch by UpdateMesh at each iteration, so the tails are simply
	// dropped at the end of the parallel processing (no merge needed).
	// A star repoint record of the collapse phase: the welded vertex
	// and the start of its new reference segment inside the appending
	// body tail (relative to the base size)
	struct RefAppend {
		u_int vertex;
		u_int tailStart;
	};

	struct CollapseContext {
		// Cache aligned: the tail grows inside the parallel processing of
		// the closures (one context per thread)
		CacheAlignedVector<SimplifyRef> refsTail;
		CacheAlignedVector<RefAppend> refAppends;
		// The vertices moved by the welds of the context (the screen
		// projection recompute list of the next iteration)
		CacheAlignedVector<u_int> movedVertices;
		// The triangles whose recorded candidates the welds
		// invalidated (the re-evaluation list of the next iteration,
		// recorded only while the evaluation cache is active)
		CacheAlignedVector<u_int> touchedTriangles;
		u_int deletedCount = 0;
	};

	// The triangle fields in homogeneous vectors (structure of arrays):
	// the passes use different fields (the closure passes only read the
	// vertex indices, the flag scans only read the flags, the sort
	// comparator only reads the errors), so each pass streams only what
	// it uses instead of the whole interleaved record
	// The triangle vertex indices in one flat array, three consecutive
	// entries per triangle (v(j, tid) = triangleFlip[tid].v[j]): every
	// consumer reads two or three corners of a triangle, so the
	// interleaved chunk keeps them in the same cache line, and the flat
	// array keeps the data pointer in a register through the hot loops
	// (the previous array of three vectors reloaded the member pointer
	// and re-derived the byte offset for every reference)
	// Cache aligned: the compaction gathers stream these arrays (and
	// the scratch below), and the swap of the gather turns the scratch
	// into the mesh array - the alignment survives every compaction,
	// and every pass of the next iteration (the evaluation, the
	// collect, the star walks) reads streams starting on line
	// boundaries
	// The aligned position record: a Point padded to the 16 byte
	// SIMD width, so the array elements never straddle a cache line
	// (four per 64 byte line exactly) and the block copies of the
	// streaming passes move aligned 16 byte chunks
	struct alignas(16) VPoint : Point {
		using Point::Point;

		VPoint &operator=(const Point &p) {
			Point::operator=(p);
			return *this;
		}
	};
	CacheAlignedVector<VPoint> vertexP;
	// The per triangle record of the flip test: the corner indices
	// and the geometry normal travel together (the flip test reads
	// both for every reference of its star walks, the hottest loop
	// of the run), so one line carries what one reference needs.
	// The record carries no heading alignment on purpose: measured,
	// the line straddling of the drifting records (the 24 byte
	// payload does not divide the 64 byte line) costs less than the
	// padding of an aligned record - the alignment inflates the
	// array by 33 to 167 percent, and the capacity pressure loses
	// more than the saved second line fetches win (the 64 byte
	// aligned record measured +1.4s on the plane, the 32 byte one
	// measured flat, the packed one below)
	struct TriangleFlipRecord {
		u_int v[3];
		Normal geometryN;
	};
	CacheAlignedVector<TriangleFlipRecord> triangleFlip;
	// The three collapse errors of a triangle, interleaved (err(j, tid) =
	// triangleErr[3*tid + j]): the compactions move them in one
	// contiguous 12 byte block like the vertex indices, and the passes
	// that read the three errors of a triangle read one cache line
	// instead of three streams
	CacheAlignedVector<float> triangleErr;
	// The collapse point choice of each edge error (0, 1 or 2: the two
	// endpoints or their midpoint), 2 bits per corner, packed in one byte
	// per triangle. The choice is recorded by UpdateTriangleError together
	// with the error, so that the candidate evaluation can reconstruct the
	// collapse point without re-evaluating the quadric error
	CacheAlignedVector<unsigned char> triangleErrChoice;
	// The triangle flags as one byte per flag (and not std::vector<bool>):
	// the collapses of the parallel closure processing write the flags of
	// their (disjoint) triangles from multiple threads, and the packed
	// bits of a vector<bool> would share bytes between triangles: the
	// read-modify-write of the bit updates would race and lose updates.
	// One byte per flag keeps every write on its own address.
	ScalableVector<unsigned char> triangleDeleted;
	CacheAlignedVector<unsigned char> triangleDirty;
	// The recorded candidate of every triangle (the corner its last
	// evaluation selected, or NULL_INDEX when no corner passed) and
	// its validity flag. The evaluation of a triangle reproduces its
	// recorded outcome exactly while its inputs are unchanged, so the
	// flag turns the evaluation from a full rescreening of the mesh
	// into a recompute of the triangles touched by the collapses. The
	// collapses clear the flag on every triangle whose inputs changed:
	// the triangles of the collapsed edge stars (rewired, or with a
	// moved vertex) and, through the star walks, the triangles whose
	// flip tests read them (the tests walk the stars of the endpoints
	// and read the slots and the positions of their triangles). The
	// compaction moves the record and the flag with the triangle
	CacheAlignedVector<u_int> candidateVertexIndex;
	CacheAlignedVector<unsigned char> candidateValid;
	// The per vertex generation of the star invalidation: the current
	// iteration generation is compared against the vertex counter, so
	// a vertex star is walked at most once per iteration however many
	// collapses touch it. The concurrent plain stores of the same
	// value are the principle 2 idempotent shared writes
	ScalableVector<u_int> vertexInvalidatedGen;
	u_int invalidationGen = 1;
	// Run state of the shape-level mode (InitRun / SurveyErrorKeys /
	// DrainAtError): the iteration counter of the run, the live triangle
	// count at the run start and the deletions of the whole run (the
	// deferred compactions leave the deleted triangles in the arrays, so
	// the live estimate subtracts them)
	size_t runIteration = 0;
	size_t runStartTriangleCount = 0;
	size_t runTotalDeletedTriangles = 0;
	// The deferred reference rebuild accounting: the star segments
	// appended since the last rebuild (merged into the reference base
	// at the end of every collapse phase; their superseded entries and
	// the deleted triangles' entries stay behind as garbage until the
	// rebuild), the triangles deleted since the last rebuild and the
	// live triangle count right after the last rebuild. The mesh
	// update rebuilds the reference list only when the accumulated
	// garbage exceeds one eighth of the live references: below that
	// the walks carry a negligible overhead and the O(live mesh)
	// count/prefix/fill passes cost more than they save
	size_t staleRefCount = 0;
	size_t uncompactedDeletions = 0;
	size_t rebuildLiveTriangleCount = 0;
	// An appended star block of a collapse wave: the tail segment, the
	// repoint records of its welded vertices and the screen projection
	// recompute list of the vertices they moved
	struct RefAppendBlock {
		CacheAlignedVector<SimplifyRef> refsTail;
		CacheAlignedVector<RefAppend> refAppends;
		CacheAlignedVector<u_int> movedVertices;
		CacheAlignedVector<u_int> touchedTriangles;
	};
	// The star segments appended by the collapse waves of the current
	// iteration, with the repoint records of their welded vertices:
	// handed over by the closure processors, consumed and cleared by
	// the merge of each wave
	ScalableVector<RefAppendBlock> iterationRefAppends;
	// The screen projection recompute list: the vertices moved by the
	// collapse waves of the current iteration, accumulated by the
	// merges and consumed by the precompute of the next iteration (the
	// first iteration finds it empty and computes the whole mesh, which
	// starts fully invalid)
	ScalableVector<u_int> phaseMovedVertices;
	// The incremental candidate machinery of the evaluation cache:
	// the kept candidate list (the triangles whose record carries a
	// candidate at or below the drain threshold, in ascending order -
	// the collect of an active cache gathers its keys from this list
	// instead of scanning the mesh, exactly reproducing the full
	// collect: the same set, the same order), the found candidate
	// count the list no longer sees (the candidates above the
	// threshold), and the triangles whose records the collapse waves
	// invalidated (the re-evaluation list: the welds are the only
	// changes of the records, so recomputing exactly those
	// reproduces the full evaluation)
	ScalableVector<u_int> candidateKeptList;
	// The survivor scratch of the kept list maintenance (the scan+gather
	// destination: it persists so the drain iterations only shrink it)
	ScalableVector<u_int> keptListScratch;
	size_t foundCandidateCount = 0;
	ScalableVector<u_int> phaseTouchedTriangles;
	// The evaluation cache activates only once the run is out of the
	// production phase: while the selected batch is a large share of
	// the mesh, the collapses rewrite nearly everything, the records
	// would be invalidated as fast as they are written and the star
	// walks would cost more than the skipped rescreening saves. The
	// switch is a latch (the drain never returns to the production
	// ratios) and is written once per iteration, between the selection
	// and the parallel phases, so the plain read needs no
	// synchronization
	bool evalCacheActive = false;
	// The scratch buffers of the triangle compaction (UpdateMesh and
	// the export of ExportExtMesh): the surviving triangle fields are
	// gathered out of
	// place, one field at a time, into these persistent buffers, and
	// the mesh array is swapped with its scratch (no copy back). They
	// persist across the compactions: after the swap they hold the
	// previous (larger) arrays, so the next compaction only shrinks
	// them (a resize down initializes nothing) and the gathers
	// overwrite them completely - the one time initialization is paid
	// at the first compaction only. Cache aligned like the mesh arrays
	// above: the swapped scratch keeps the alignment of the mesh arrays
	// across the compactions
	struct CompactionScratch {
		CacheAlignedVector<u_int> index;
		CacheAlignedVector<TriangleFlipRecord> flip;
		CacheAlignedVector<float> err;
		CacheAlignedVector<unsigned char> errChoice;
		CacheAlignedVector<unsigned char> dirty;
		CacheAlignedVector<u_int> candidateVertexIndex;
		CacheAlignedVector<unsigned char> candidateValid;
		CacheAlignedVector<u_int> nv;
	} compactionScratch;
	// The persistent candidate vertex map of the sparse closure path
	// (ComputeCandidateClosures): only the entries of the current
	// call's candidate endpoints are set - the star walks of the
	// relation generator read the map at every corner of their
	// triangles and must see NULL_INDEX everywhere else - and the
	// entries of the previous call are cleared through the saved list
	// below. Grown once, at the first call with few candidates
	ScalableVector<u_int> candVertexOfVertexSparse;
	// The endpoints set by the previous sparse call (the clear list)
	ScalableVector<u_int> candVertexSet;

	// The neighborhood version cache. The neighborhood version of a
	// vertex changes when the vertex or one of its neighbors moves: a
	// triangle record captures the versions of its three corners at
	// evaluation time, and it is still valid while they all match (the
	// evaluation is a pure function of the stars of the corners, and any
	// triangle of a corner star carries the corner, so the version bumps
	// of the moved vertex stars cover every record input)
	//
	// The per vertex versions are relaxed fetch_adds (the accepted atomic
	// pattern of the reference counts): the bump walks of a weld run on
	// the stars of its own collapse endpoints, the one case where the
	// two segment star arithmetic is valid, and the bumps on the shared
	// neighbors of concurrent closures are plain counter increments
	ScalableVector<std::atomic<u_int>> vertexNV;
	// The corner versions captured by each triangle record, interleaved
	// like the errors (3 per triangle), cache aligned like the other
	// triangle fields
	CacheAlignedVector<u_int> triangleNV;

	size_t GetTriangleCount() const { return triangleFlip.size(); }

	void ResizeTriangles(const size_t count) {
		triangleFlip.resize(count);
		triangleErr.resize(count * 3);
		triangleErrChoice.resize(count);
		triangleDeleted.resize(count);
		triangleDirty.resize(count);
		candidateVertexIndex.resize(count);
		candidateValid.resize(count);
		triangleNV.resize(count * 3);
	}

	// The vertex fields in homogeneous vectors (structure of arrays),
	// like the triangle fields: the hot passes read different fields
	// (Flipped and the error evaluation read the positions and the
	// quadrics, the reference walks read tstart/tcount, the candidate
	// evaluation reads the border flags), so each pass streams only
	// what it uses instead of the whole interleaved record
	ScalableVector<Normal> vertexNorm;
	ScalableVector<UV> vertexUV;
	ScalableVector<Spectrum> vertexCol;
	ScalableVector<float> vertexAlpha;
	// One byte per flag (same rationale as the triangle flags)
	ScalableVector<unsigned char> vertexBorder;
	// One byte per vertex: frozen vertices (e.g. points shared by several
	// submeshes of a shape) are preserved -- any collapse edge touching a
	// frozen endpoint is rejected. Empty = no constraint
	ScalableVector<unsigned char> vertexFrozen;
	ScalableVector<u_int> vertexTstart;
	ScalableVector<u_int> vertexTcount;
	ScalableVector<SymmetricMatrix> vertexQ;

	size_t GetVertexCount() const { return vertexP.size(); }

	void ResizeVertices(const size_t count) {
		vertexP.resize(count);
		vertexNorm.resize(count);
		vertexUV.resize(count);
		vertexCol.resize(count);
		vertexAlpha.resize(count);
		vertexBorder.resize(count);
		vertexFrozen.assign(count, 0);
		vertexTstart.resize(count);
		vertexTcount.resize(count);
		vertexQ.resize(count);
		vertexInvalidatedGen.resize(count);
		// The atomics are not copyable: construct the array once instead
		// of growing it (ResizeVertices runs once, at the mesh
		// initialization)
		if (vertexNV.empty())
			vertexNV = ScalableVector<std::atomic<u_int>>(count);
	}
	// The vertex -> triangle references in homogeneous vectors (structure
	// of arrays): the closure CSR passes (the count, the fill and the
	// relation generator) and the border identification read only the
	// triangle indices, so they stream the dedicated u_int array instead
	// of fetching interleaved records to read half of them. The corner
	// index only holds values in [0, 3), so one byte is enough. Only
	// Flipped and UpdateTriangles need both fields (in their segment loops).
	ScalableVector<u_int> refTid;
	ScalableVector<unsigned char> refTvertex;

	CameraConstPtr camera;
	float edgeScreenSize;

	u_int deletedTriangles;
	bool hasNormals, hasUVs, hasColors, hasAlphas, preserveBorder;

	// Cached screen space projections of the vertices (normalized
	// coordinates), lazily computed and invalidated when a vertex moves.
	// Only used when edgeScreenSize > 0.
	//
	// The caches are precomputed at the beginning of each iteration, so the
	// parallel phases never lazily write the entries: the closures can share
	// (read only) vertices, and the lazy writes would otherwise race between
	// closures on the shared entries. The vertices moved by the collapses
	// still have their cache invalidated and lazily recomputed, but only
	// within a single closure (their triangles all belong to the collapsing
	// closure). The validity/visibility flags are one byte per vertex (not
	// bit packed): the bit read-modify-write of e.g. std::vector<bool>
	// would race between closures.
	ScalableVector<float> vertexScreenX;
	ScalableVector<float> vertexScreenY;
	ScalableVector<std::uint8_t> vertexScreenValid;    // the projection has been computed
	ScalableVector<std::uint8_t> vertexScreenVisible;  // and the vertex is visible

	// Select the n lowest keys of the array: a MSB first radix descent
	// on the 16 bit digits of the keys finds the threshold of the n
	// lowest ones, then they are compacted out of place.
	//
	// The keys are unique (the triangle index is in the low bits), so
	// the selected set is exactly the prefix std::nth_element would
	// have partitioned with, and the sort that follows produces the
	// same sequence whatever the order of the selected entries: the
	// compaction does not need to preserve it.
	//
	// The descent histograms one digit per level into one histogram per
	// thread (tbb::combinable, without any atomic) and combines them
	// serially. Only the keys sharing the digits fixed so far are
	// counted (the prefix test of the histogram passes: no compaction
	// happens during the search). The descent always ends on an exact
	// bin boundary - the last level at the latest, where a bin holds at
	// most one of the unique keys - so the selected set is exactly the
	// keys with key >> thresholdShift <= threshold, a single comparison
	// the compaction can test.
	//
	// The compaction is out of place in fixed size chunks: the chunks
	// count their selected keys, the offsets are the prefix of the
	// counts and each chunk copies into its own slot range (disjoint,
	// without any atomic). The swap releases the original array (several
	// hundreds of MB in the first iterations) before the sort runs on
	// the selected one.
	void SelectLowestKeys(ScalableVector<CandidateKey> &keys, const size_t n) {
		const size_t keyCount = keys.size();
		if (keyCount <= n)
			return;

		// The digit of the level and the prefix fixed so far
		unsigned thresholdShift;
		std::uint64_t threshold;
		{
			std::uint64_t prefix = 0;
			unsigned fixedBits = 0;
			size_t remaining = n;
			bool found = false;

			for (unsigned level = 0; level < 4 && !found; ++level) {
				const unsigned digitShift = 48 - 16 * level;

				// Histogram of the digit of the survivors, one per
				// thread
				tbb::combinable<ScalableVector<u_int>> localHistograms;
				tbb::parallel_for(tbb::blocked_range<size_t>(0, keyCount, 262144),
					[&](const tbb::blocked_range<size_t> &r) {
						ScalableVector<u_int> &localHistogram = localHistograms.local();
						if (localHistogram.empty())
							localHistogram.resize(65536, 0);

						for (size_t i = r.begin(); i < r.end(); ++i) {
							const std::uint64_t key = keys[i].key;

							// Only the keys sharing the digits fixed so
							// far (all of them at the first level)
							if (fixedBits && (key >> (64 - fixedBits)) != prefix)
								continue;

							++localHistogram[(key >> digitShift) & 0xffffu];
						}
					});

				// Combine the per thread histograms and scan for the
				// bin holding the rank
				ScalableVector<u_int> histogram(65536, 0);
				localHistograms.combine_each([&](const ScalableVector<u_int> &localHistogram) {
					for (size_t b = 0; b < 65536; ++b)
						histogram[b] += localHistogram[b];
				});

				size_t cumulative = 0;
				for (u_int digit = 0; digit < 65536; ++digit) {
					const size_t count = histogram[digit];
					// The prefix value of the digits fixed so far plus
					// this one (the value of the top fixedBits + 16 bits
					// of the key, the space of the threshold comparison
					// below)
					const std::uint64_t extendedPrefix = (prefix << 16) | digit;

					// The rank lands on the start of the bin: only the
					// keys below it are selected
					if (cumulative == remaining) {
						threshold = extendedPrefix - 1;
						thresholdShift = 64 - fixedBits - 16;
						found = true;
						break;
					}

					// The rank lands inside or at the end of the bin
					if (cumulative + count >= remaining) {
						if (cumulative + count == remaining) {
							// At the end: the whole bin is selected
							threshold = extendedPrefix;
							thresholdShift = 64 - fixedBits - 16;
							found = true;
							break;
						}

						// Inside: fix the digit and descend to the next
						// level with the reduced rank
						prefix = extendedPrefix;
						fixedBits += 16;
						remaining -= cumulative;
						break;
					}

					cumulative += count;
				}
			}
		}

		// Compact the selected keys out of place in fixed size chunks
		const size_t chunkSize = 262144;
		const size_t chunkCount = (keyCount + chunkSize - 1) / chunkSize;
		ScalableVector<size_t> chunkSelectedCounts(chunkCount, 0);
		tbb::parallel_for(size_t(0), chunkCount, [&](size_t c) {
			const size_t iBegin = c * chunkSize;
			const size_t iEnd = std::min(iBegin + chunkSize, keyCount);

			size_t selectedCount = 0;
			for (size_t i = iBegin; i < iEnd; ++i) {
				if ((keys[i].key >> thresholdShift) <= threshold)
					++selectedCount;
			}
			chunkSelectedCounts[c] = selectedCount;
		});

		// The chunk offsets (the prefix of the chunk counts)
		ScalableVector<size_t> chunkOffsets(chunkCount);
		size_t selectedTotal = 0;
		for (size_t c = 0; c < chunkCount; ++c) {
			chunkOffsets[c] = selectedTotal;
			selectedTotal += chunkSelectedCounts[c];
		}

		// The chunk slot ranges are disjoint
		ScalableVector<CandidateKey> selectedKeys(selectedTotal);
		tbb::parallel_for(size_t(0), chunkCount, [&](size_t c) {
			const size_t iBegin = c * chunkSize;
			const size_t iEnd = std::min(iBegin + chunkSize, keyCount);

			size_t k = chunkOffsets[c];
			for (size_t i = iBegin; i < iEnd; ++i) {
				if ((keys[i].key >> thresholdShift) <= threshold)
					selectedKeys[k++] = keys[i];
			}
		});

		// Release the original array and take the selected one
		keys.swap(selectedKeys);
	}

	bool CollapseEdge(const size_t trinagleIndex, const size_t startVertexIndex,
			CollapseContext &ctx, ScalableVector<unsigned char> &deleted0, ScalableVector<unsigned char> &deleted1) {
		if (triangleDeleted[trinagleIndex])
			return false;
		if (triangleDirty[trinagleIndex])
			return false;

		// The triangle corner vertex indices, used all along the
		// function. Three scalars: an array would sit on the stack (the
		// dynamic corner selection below forces it out of the
		// registers) and every constant index use would become a
		// reload
		const auto& vFlip = triangleFlip[trinagleIndex].v;
		const u_int triVertex0 = vFlip[0];
		const u_int triVertex1 = vFlip[1];
		const u_int triVertex2 = vFlip[2];

		// The collapse endpoints, selected between the scalars (a
		// register selection, no memory)
		const u_int nextVertexIndex = TRI_NEXT[startVertexIndex];
		const u_int i0 = (startVertexIndex == 0) ? triVertex0 :
			(startVertexIndex == 1) ? triVertex1 : triVertex2;
		const u_int i1 = (nextVertexIndex == 0) ? triVertex0 :
			(nextVertexIndex == 1) ? triVertex1 : triVertex2;

		// Border check
		if (vertexBorder[i0] != vertexBorder[i1])
			return false;

		// Frozen check: an edge whose REMOVED endpoint (i1) is frozen never
		// collapses (the shared point would be torn from the other
		// submeshes). An edge whose SURVIVING endpoint (i0) is frozen is
		// allowed, with the collapse point forced to the frozen point's own
		// position below, so it never moves
		if (!vertexFrozen.empty() && vertexFrozen[i1])
			return false;

		// The collapse point is reconstructed from the choice recorded
		// with the error, instead of a fresh quadric evaluation: the
		// records are updated by every weld that touches the triangle
		// (the same invalidation that feeds the touched list), so at
		// the attempt the choice is always current and the
		// reconstruction is exactly the point the evaluation would
		// compute again - measured bitwise equal on all the 13.4M
		// attempts of the Lucy run. The border check above guarantees
		// equal border flags here, so the border branch of the record
		// is not needed
		unsigned int choice =
			(triangleErrChoice[trinagleIndex] >> (2*startVertexIndex)) & 3;
		// A frozen surviving endpoint never moves: the collapse point is
		// its own position (choice 0), whatever the recorded choice says
		if (!vertexFrozen.empty() && vertexFrozen[i0])
			choice = 0;
		Point p;
		if (choice == 2)
			p = (vertexP[i0] + vertexP[i1]) / 2;
		else
			p = (choice == 1) ? vertexP[i1] : vertexP[i0];

		// true/false if the triangles referencing the vertex are deleted
		deleted0.resize(vertexTcount[i0]);
		deleted1.resize(vertexTcount[i1]);

		// Don't remove if flipped
		if (Flipped(p, i0, i1, ctx, deleted0))
			return false;
		if (Flipped(p, i1, i0, ctx, deleted1))
			return false;

		// Save original vertex information
		const Point triPoint0 = vertexP[triVertex0];
		const Point triPoint1 = vertexP[triVertex1];
		const Point triPoint2 = vertexP[triVertex2];

		const Normal triNorm0 = vertexNorm[triVertex0];
		const Normal triNorm1 = vertexNorm[triVertex1];
		const Normal triNorm2 = vertexNorm[triVertex2];

		const UV triUV0 = vertexUV[triVertex0];
		const UV triUV1 = vertexUV[triVertex1];
		const UV triUV2 = vertexUV[triVertex2];

		const Spectrum triCol0 = vertexCol[triVertex0];
		const Spectrum triCol1 = vertexCol[triVertex1];
		const Spectrum triCol2 = vertexCol[triVertex2];

		const float triAlpha0 = vertexAlpha[triVertex0];
		const float triAlpha1 = vertexAlpha[triVertex1];
		const float triAlpha2 = vertexAlpha[triVertex2];

		// Not flipped, so remove edge
		vertexP[i0] = p;
		// The vertex moved: invalidate its cached screen projection and
		// record it for the recompute of the next iteration (the welds
		// are the only invalidations of the cache, so the recorded list
		// is exactly the invalid set)
		vertexScreenValid[i0] = false;
		ctx.movedVertices.push_back(u_int(i0));
		vertexQ[i0] += vertexQ[i1];

		// Interpolate the other vertex attributes. The collapse point
		// lies on the (i0, i1) edge of this triangle - an endpoint or
		// the midpoint, per the choice above - so its barycentric
		// coordinates against the triangle are the convex combination
		// of the two edge corners only: the third corner carries no
		// weight. The former general form (the cross products and the
		// length ratios of a ray hit test) computed these weights
		// through a long detour, from a float noise standpoint: the
		// float midpoint sits about one ulp off the geometric edge
		// line, so the computed weights carried a third corner term
		// of the rounding scale, and the containment test of the hit
		// form then failed at random on the sign of that noise -
		// those welds fell back to the corner attributes of an
		// arbitrary corner. The trivial weights are the exact
		// coordinates of the point, and the interpolated attributes
		// of the former noise driven fallback cases change with them
		// (the collapse decisions, the positions and the face counts
		// are untouched - verified against the reference oracles).
		// Only the exactly degenerate triangle keeps a guard: the
		// welds can align the three corners exactly, and the former
		// NaN weights detected it and kept the corner attributes
		const Vector crossTri = Cross(triPoint1 - triPoint0, triPoint2 - triPoint0);
		const bool degenerate = (crossTri.x == 0.f) && (crossTri.y == 0.f) && (crossTri.z == 0.f);

		float b[3] = { 0.f, 0.f, 0.f };
		if (!degenerate) {
			b[startVertexIndex] = (choice == 0) ? 1.f : ((choice == 2) ? .5f : 0.f);
			b[nextVertexIndex] = 1.f - b[startVertexIndex];
		} else {
			b[0] = 1.f;
			b[1] = 0.f;
			b[2] = 0.f;
		}

		if (hasNormals)
			vertexNorm[i0] = Normalize(b[0] * triNorm0 + b[1] * triNorm1 + b[2] * triNorm2);
		if (hasUVs)
			vertexUV[i0] = b[0] * triUV0 + b[1] * triUV1 + b[2] * triUV2;
		if (hasColors)
			vertexCol[i0] = b[0] * triCol0 + b[1] * triCol1 + b[2] * triCol2;
		if (hasAlphas)
			vertexAlpha[i0] = b[0] * triAlpha0 + b[1] * triAlpha1 + b[2] * triAlpha2;

		const size_t tstart = refTid.size() + ctx.refsTail.size();

		UpdateTriangles(i0, i0, deleted0, ctx);
		UpdateTriangles(i0, i1, deleted1, ctx);

		const size_t tcount = (refTid.size() + ctx.refsTail.size()) - tstart;

		// Append the new references to the local tail and repoint the vertex.
		// The merge at the end of the collapse phase carries the tail into
		// the reference base when the rebuild is deferred (UpdateMesh
		// rebuilds the whole list only when the garbage accumulated
		// since the last rebuild exceeds its threshold), so the record
		// below lets the merge rewrite the start into the merged layout
		vertexTstart[i0] = u_int(tstart);
		vertexTcount[i0] = u_int(tcount);
		ctx.refAppends.push_back(RefAppend{ u_int(i0), u_int(tstart - refTid.size()) });

		return true;
	}

	// Check if a triangle flips when this edge is removed
	// Check if a triangle flips when this edge is removed.
	//
	// The update of the per reference deleted flags is a compile time
	// decision: the candidate evaluation calls Flipped without flags
	// (tens of millions of times per iteration) and the runtime null
	// pointer tests disappear from the generated loop instead of being
	// re-tested for every reference.
	template<bool recordDeleted>
	bool FlippedImpl(const Point &p, const size_t i0, const size_t i1,
			const CollapseContext &ctx,
			ScalableVector<unsigned char> *deleted) const {
		const u_int tstart0 = vertexTstart[i0];
		const u_int tcount0 = vertexTcount[i0];

		// Process one reference: returns true when the triangle flips.
		// (A lambda so that the two segment loops below share the source
		// and the compiler inlines it in both)
		auto processReference = [&](const size_t k, const SimplifyRef &ref) -> bool {
			const size_t tid = ref.tid;

			if (triangleDeleted[tid])
				return false;

			const u_int s = ref.tvertex;
			const auto &vFlip = triangleFlip[tid].v;
			const u_int id1 = vFlip[TRI_NEXT[s]];
			const u_int id2 = vFlip[TRI_PREV[s]];

			// Delete ?
			if (id1 == i1 || id2 == i1) {
				if constexpr (recordDeleted)
					(*deleted)[k] = 1;
				return false;
			}

			// Check if the triangle is too narrow. Same test as
			// AbsDot(Normalize(d1), Normalize(d2)) > .999f, rewritten with
			// squared quantities to avoid the normalizations (i.e. the
			// square roots): |d1.d2| / (|d1| |d2|) > .999f. By Lagrange's
			// identity, |d1|^2 |d2|^2 = (d1.d2)^2 + |cross|^2, so the
			// test is derived from d1DotD2^2 and the cross product length
			// (computed for the normal side test below) without the two
			// extra dot products:
			// (d1.d2)^2 (1 - c) > c |cross|^2 with c = .999f^2,
			// folded to the constant ratio C = (1 - c) / c so the
			// test costs one multiply less (the two sides of the
			// comparison round through another sequence than the
			// unfolded form, but the reference runs measured no
			// borderline triangle judged differently: the exported
			// mesh checksums and the decision traces are identical
			// on all the stress scenes)
			// (The rounding differs from the two dot products form, so
			// borderline triangles can be judged differently)
			const Vector d1 = vertexP[id1] - p;
			const Vector d2 = vertexP[id2] - p;
			const float d1DotD2 = Dot(d1, d2);
			const Vector cross(Cross(d1, d2));
			const float crossSq = Dot(cross, cross);
			constexpr float narrowCosSq = .999f * .999f;
			constexpr float C = (1.f - narrowCosSq) / narrowCosSq;
			if (d1DotD2 * d1DotD2 * C - crossSq > 0.f)
				return true;

			// Check if the Normal is changing side. Same test as
			// Dot(Normalize(Cross(d1, d2)), t.geometryN) < .2f, rewritten
			// with squared quantities to avoid the square roots:
			// (cross . N) / |cross| < .2f. A zero cross product (degenerate
			// case) falls through like the NaN of the original test.
			if (crossSq > 0.f) {
				const float crossDotN = Dot(Normal(cross), triangleFlip[tid].geometryN);
				if (crossDotN <= 0.f) return true;
				constexpr float D = .2f * .2f;
				if (std::signbit(crossDotN * crossDotN - D * crossSq)) return true;
			}

			if constexpr (recordDeleted)
				(*deleted)[k] = 0;

			return false;
		};

		// The references of the vertex are contiguous: the ones in the
		// global baseline and the ones appended to the collapse tail form
		// two segments, so the base/tail test is hoisted out
		// of the loops instead of being re-evaluated (with the context
		// reload it forces) for every reference. The candidate
		// evaluation has an empty tail: its whole loop reads the baseline
		// with no test at all
		const size_t baseSize = refTid.size();
		const size_t baseRefCount = (tstart0 < baseSize) ?
				std::min<size_t>(tcount0, baseSize - tstart0) : 0;

		for (size_t k = 0; k < baseRefCount; ++k) {
			if (processReference(k,
					SimplifyRef{ refTid[tstart0 + k], refTvertex[tstart0 + k] }))
				return true;
		}
		for (size_t k = baseRefCount; k < tcount0; ++k) {
			if (processReference(k, ctx.refsTail[tstart0 + k - baseSize]))
				return true;
		}

		return false;
	}

	// Without the per reference deleted flags (candidate evaluation)
	bool Flipped(const Point &p, const size_t i0, const size_t i1,
			const CollapseContext &ctx) const {
		return FlippedImpl<false>(p, i0, i1, ctx, nullptr);
	}

	// With the per reference deleted flags (edge collapse): a reference,
	// non null by construction
	bool Flipped(const Point &p, const size_t i0, const size_t i1,
			const CollapseContext &ctx, ScalableVector<unsigned char> &deleted) const {
		return FlippedImpl<true>(p, i0, i1, ctx, &deleted);
	}

	// Invalidate the recorded candidates of the triangles of a vertex
	// star: their flip tests walk the star and read the slots and the
	// positions of its triangles, so any change of the star content (a
	// deletion, a rewire, a move of a co-vertex) makes the recorded
	// outcome stale. The per vertex generation dedups the walks within
	// the iteration; the plain stores of the same value, on both the
	// generation and the validity flag, are the principle 2 idempotent
	// shared writes
	void InvalidateVertexStar(const size_t v, CollapseContext &ctx) {
		// The records of an inactive cache are never read: no walk
		if (!evalCacheActive)
			return;
		if (vertexInvalidatedGen[v] == invalidationGen)
			return;
		vertexInvalidatedGen[v] = invalidationGen;

		// The references of the vertex are contiguous: the ones in
		// the global baseline and the ones appended to the collapse
		// tail form two segments (like in FlippedImpl)
		const u_int tstart = vertexTstart[v];
		const u_int tcount = vertexTcount[v];
		const size_t baseSize = refTid.size();
		const size_t baseRefCount = (tstart < baseSize) ?
				std::min<size_t>(tcount, baseSize - tstart) : 0;

		// The flags are cleared and the triangles recorded for the
		// re-evaluation of the next iteration (a triangle invalidated
		// by several walks is recorded several times: the list is
		// sorted and deduplicated before use)
		for (size_t k = 0; k < baseRefCount; ++k) {
			const u_int t = refTid[tstart + k];
			candidateValid[t] = 0;
			ctx.touchedTriangles.push_back(t);
		}
		for (size_t k = baseRefCount; k < tcount; ++k) {
			const u_int t = ctx.refsTail[tstart + k - baseSize].tid;
			candidateValid[t] = 0;
			ctx.touchedTriangles.push_back(t);
		}
	}

	// Update triangle connections and edge error after a edge is collapsed
	void UpdateTriangles(const size_t i0, const size_t vertexIndex,
			const ScalableVector<unsigned char> &deleted, CollapseContext &ctx) {
		const u_int tstart = vertexTstart[vertexIndex];
		const u_int tcount = vertexTcount[vertexIndex];

		// Process one reference (a lambda so that the two segment loops
		// below share the source and the compiler inlines it in both)
		auto processReference = [&](const size_t k, const SimplifyRef &r) {
			const size_t tid = r.tid;

			// The corners of the reference (the triangles of the walked
			// star) carry every neighbor of the moved vertex: their
			// neighborhood versions change, and with them the records of
			// the triangles that depend on their stars
			{
				const auto &vBump = triangleFlip[tid].v;
				for (size_t j = 0; j < 3; ++j)
					vertexNV[vBump[j]].fetch_add(1, std::memory_order_relaxed);
			}

			if (triangleDeleted[tid])
				return;

			if (deleted[k]) {
				triangleDeleted[tid] = true;
				ctx.deletedCount++;

				// The triangles whose flip tests walked the deleted
				// triangle read a changed star: their recorded
				// candidates are stale. The walks of the two collapsed
				// edge endpoints are redundant with the rewire branch
				// below (the loops invalidate their stars) but the
				// generation dedup makes them free after the first one
				const auto &vFlipDel = triangleFlip[tid].v;
				InvalidateVertexStar(vFlipDel[0], ctx);
				InvalidateVertexStar(vFlipDel[1], ctx);
				InvalidateVertexStar(vFlipDel[2], ctx);
				return;
			}

			auto &vFlipRewire = triangleFlip[tid].v;
			vFlipRewire[r.tvertex] = u_int(i0);
			triangleDirty[tid] = true;
			UpdateTriangleError(tid);

			// The triangle slots (or the position of the moved vertex
			// they share) changed: the recorded candidate of this
			// triangle is stale, and so are the ones of the triangles
			// whose flip tests read it - they walk the stars of its
			// other two vertices and read their slots and positions
			candidateValid[tid] = 0;
			if (evalCacheActive)
				ctx.touchedTriangles.push_back(u_int(tid));
			InvalidateVertexStar(vFlipRewire[TRI_NEXT[r.tvertex]], ctx);
			InvalidateVertexStar(vFlipRewire[TRI_PREV[r.tvertex]], ctx);

			ctx.refsTail.push_back(r);
		};

		// The references of the vertex are contiguous: the ones in the
		// global baseline and the ones appended to the collapse tail form
		// two segments, so the base/tail test is hoisted out of
		// the loops (like in FlippedImpl) instead of being re-evaluated
		// for every reference
		const size_t baseSize = refTid.size();
		const size_t baseRefCount = (tstart < baseSize) ?
				std::min<size_t>(tcount, baseSize - tstart) : 0;

		for (size_t k = 0; k < baseRefCount; ++k)
			processReference(k,
					SimplifyRef{ refTid[tstart + k], refTvertex[tstart + k] });
		for (size_t k = baseRefCount; k < tcount; ++k)
			processReference(k, ctx.refsTail[tstart + k - baseSize]);
	}

	// The compaction index scan: the running count of the surviving
	// triangles is the destination of a survivor, so the final pass
	// writes index[dst] = source (the compaction gathers then read the
	// sources through it). The TBB scan guarantee: the final pass
	// carries the true prefix, so the destinations are exactly the
	// ones of the serial running count
	class CompactionIndexScan {
		const Simplify &mesh;
		CacheAlignedVector<u_int> &index;
		size_t survivorCount;

	public:
		CompactionIndexScan(const Simplify &p_mesh, CacheAlignedVector<u_int> &p_index)
			: mesh(p_mesh), index(p_index), survivorCount(0) { }
		CompactionIndexScan(CompactionIndexScan &other, tbb::split)
			: mesh(other.mesh), index(other.index), survivorCount(0) { }

		void operator()(const tbb::blocked_range<size_t> &range, tbb::pre_scan_tag) {
			for (size_t i = range.begin(); i < range.end(); ++i)
				survivorCount += 1u - mesh.triangleDeleted[i];
		}

		void operator()(const tbb::blocked_range<size_t> &range, tbb::final_scan_tag) {
			for (size_t i = range.begin(); i < range.end(); ++i) {
				if (!mesh.triangleDeleted[i])
					index[survivorCount++] = u_int(i);
			}
		}

		void reverse_join(CompactionIndexScan &rhs) {
			survivorCount += rhs.survivorCount;
		}

		void assign(CompactionIndexScan &rhs) {
			survivorCount = rhs.survivorCount;
		}

		size_t getCount() const {
			return survivorCount;
		}
	};

	// Gathers the entries of a source range that pass a predicate, at
	// the running count of the scan (the compaction pattern: the
	// writes are disjoint, and the ascending source order is
	// preserved, so an ascending source comes out sorted). Used by the
	// kept candidate list maintenance, whose two filters (the
	// survivors and the re-entered entries) both run over ascending
	// sources and both feed a merge
	template<typename Predicate>
	class PredicateGatherScan {
		const ScalableVector<u_int> &source;
		ScalableVector<u_int> &dst;
		Predicate pred;
		size_t count;

	public:
		PredicateGatherScan(const ScalableVector<u_int> &p_source,
				ScalableVector<u_int> &p_dst, Predicate p_pred)
			: source(p_source), dst(p_dst), pred(p_pred), count(0) { }
		PredicateGatherScan(PredicateGatherScan &other, tbb::split)
			: source(other.source), dst(other.dst), pred(other.pred), count(0) { }

		void operator()(const tbb::blocked_range<size_t> &range, tbb::pre_scan_tag) {
			for (size_t i = range.begin(); i < range.end(); ++i)
				count += pred(i);
		}

		void operator()(const tbb::blocked_range<size_t> &range, tbb::final_scan_tag) {
			for (size_t i = range.begin(); i < range.end(); ++i) {
				if (pred(i))
					dst[count++] = source[i];
			}
		}

		void reverse_join(PredicateGatherScan &rhs) {
			count += rhs.count;
		}

		void assign(PredicateGatherScan &rhs) {
			count = rhs.count;
		}

		size_t getCount() const {
			return count;
		}
	};

	// The new index of each used vertex (the running count of the
	// scan), written in its own tstart slot for the remap
	class VertexIndexScan {
		Simplify &mesh;
		size_t count;

	public:
		VertexIndexScan(Simplify &p_mesh)
			: mesh(p_mesh), count(0) { }
		VertexIndexScan(VertexIndexScan &other, tbb::split)
			: mesh(other.mesh), count(0) { }

		void operator()(const tbb::blocked_range<size_t> &range, tbb::pre_scan_tag) {
			for (size_t i = range.begin(); i < range.end(); ++i)
				count += mesh.vertexTcount[i];
		}

		void operator()(const tbb::blocked_range<size_t> &range, tbb::final_scan_tag) {
			for (size_t i = range.begin(); i < range.end(); ++i) {
				if (mesh.vertexTcount[i])
					mesh.vertexTstart[i] = u_int(count++);
			}
		}

		void reverse_join(VertexIndexScan &rhs) {
			count += rhs.count;
		}

		void assign(VertexIndexScan &rhs) {
			count = rhs.count;
		}

		size_t getCount() const {
			return count;
		}
	};

	// Gathers a triangle field through the compaction index: the
	// scratch buffer is resized to the compacted field (a resize down
	// initializes nothing), the destinations are filled in parallel -
	// every range writes only its own disjoint destination slots and
	// reads the sources through the index (read only), so the gather
	// is race free (the in place form is not: an in place move is race
	// free only strictly left to right, the destination of a move can
	// lag deep inside the sources another thread would not have read
	// yet) - and the mesh array is swapped with the compacted scratch
	// (no copy back)
	template<typename T>
	void GatherTriangleField(CacheAlignedVector<T> &field, CacheAlignedVector<T> &scratchField,
			const CacheAlignedVector<u_int> &index, const size_t liveCount, const size_t stride) {
		scratchField.resize(liveCount * stride);
		tbb::parallel_for(tbb::blocked_range<size_t>(0, liveCount, 16384),
			[&](const tbb::blocked_range<size_t> &r) {
				for (size_t d = r.begin(); d < r.end(); ++d) {
					const size_t s = index[d];
					std::copy_n(&field[s * stride], stride, &scratchField[d * stride]);
				}
			});
		field.swap(scratchField);
	}

	// Gathers the used vertices of a field into the output view, at
	// their new compacted index (the one of the tstart slot): the
	// writes are disjoint (each used source vertex has its own
	// destination slot), so the gather runs in parallel. The ascending
	// source order is preserved
	template<typename F, typename D>
	void GatherUsedVertices(const F &field, std::span<D> dst) const {
		tbb::parallel_for(tbb::blocked_range<size_t>(0, GetVertexCount(), 16384),
			[&](const tbb::blocked_range<size_t> &r) {
				for (size_t i = r.begin(); i < r.end(); ++i) {
					if (vertexTcount[i])
						dst[vertexTstart[i]] = field[i];
				}
			});
	}

	// Compact triangles, compute edge error and build reference list
	// Returns true when the compaction and the reference rebuild were
	// deferred (see the accounting members)
	bool UpdateMesh(const size_t iteration) {
		// The triangle count is loaded once per mesh state, before and
		// after the compaction (the vertex count does not change): the
		// passes below write through the mesh arrays, so the compiler
		// can not hoist the vector size loads out of the loop
		// conditions and would otherwise reload the array bounds and
		// recompute the counts at every iteration (two loads, a
		// subtraction and the division by three, visible in the profile
		// of the compaction back edge)
		const size_t triangleCount = GetTriangleCount();
		size_t liveTriangleCount = triangleCount;
		const size_t vertexCount = GetVertexCount();

		// The reference rebuild and the compaction are deferred while
		// the garbage accumulated since the last rebuild (the appended
		// star segments and the orphaned entries of the deleted
		// triangles) stays under one eighth of the live references:
		// the walks then carry a negligible overhead, while the
		// O(live mesh) compaction and count/prefix/fill passes
		// dominate the cost of the drain iterations. The first
		// iteration always rebuilds (it builds the initial list) and
		// the deferred deletions stay in the arrays, skipped through
		// their flags by every pass that walks the triangles
		const size_t liveNow = rebuildLiveTriangleCount - uncompactedDeletions;
		const bool rebuildRefs = (iteration == 0) ||
				staleRefCount * 8 > liveNow * 3;

		if (rebuildRefs && iteration > 0) {
			// Compact the triangle arrays through the compaction index:
			// a parallel scan records the surviving triangles
			// (index[dst] = source), then each field is gathered out of
			// place in parallel (see GatherTriangleField) and the mesh
			// array is swapped with its scratch buffer (see
			// compactionScratch). The fields are gathered one by one (a
			// sequential pass per field): every pass streams a single
			// array pair and no two threads touch two different fields
			// at once
			compactionScratch.index.resize(triangleCount);
			CompactionIndexScan indexScan(*this, compactionScratch.index);
			tbb::parallel_scan(tbb::blocked_range<size_t>(0, triangleCount, 16384),
					indexScan);
			const size_t dst = indexScan.getCount();

			// The three vertex indices and the three errors are
			// contiguous blocks, one copy moves each
			GatherTriangleField(triangleFlip, compactionScratch.flip,
					compactionScratch.index, dst, 1);
			GatherTriangleField(triangleErr, compactionScratch.err,
					compactionScratch.index, dst, 3);
			GatherTriangleField(triangleNV, compactionScratch.nv,
					compactionScratch.index, dst, 3);
			GatherTriangleField(triangleErrChoice, compactionScratch.errChoice,
					compactionScratch.index, dst, 1);
			GatherTriangleField(triangleDirty, compactionScratch.dirty,
					compactionScratch.index, dst, 1);
			GatherTriangleField(candidateVertexIndex, compactionScratch.candidateVertexIndex,
					compactionScratch.index, dst, 1);
			GatherTriangleField(candidateValid, compactionScratch.candidateValid,
					compactionScratch.index, dst, 1);

			// The deleted flag of a survivor is always false: the
			// compacted flags are simply zeroed (the stale tail beyond
			// dst is dropped by the resize below)
			tbb::parallel_for(size_t(0), dst, [&](size_t d) {
				triangleDeleted[d] = false;
			});

			// The kept candidate list and the pending touched triangles
			// of an active evaluation cache remap through the compaction
			// index: both walk it with their ascending triangle ids (the
			// touched list is sorted first), the ids translate to their
			// destinations and the deleted entries drop
			if (evalCacheActive) {
				const auto remapAscending = [&](ScalableVector<u_int> &list) {
					size_t d = 0;
					size_t w = 0;
					for (const u_int s : list) {
						while ((d < dst) && (compactionScratch.index[d] < s))
							++d;
						if ((d < dst) && (compactionScratch.index[d] == s))
							list[w++] = u_int(d);
					}
					list.resize(w);
				};
				remapAscending(candidateKeptList);
				// The remap merge-walk below needs the ascending order.
				// Like the found step sort, the list reaches hundreds of
				// thousands of entries in the drain iterations, so the
				// sort is parallel (the sorted sequence is the same:
				// until the found step dedup, the equal u_int values
				// are indistinguishable)
				tbb::parallel_sort(phaseTouchedTriangles.begin(), phaseTouchedTriangles.end());
				remapAscending(phaseTouchedTriangles);
			}

			ResizeTriangles(dst);
			liveTriangleCount = dst;
		}

		if (rebuildRefs) {
		// Build the vertex -> triangles reference list (a CSR over the
		// vertices). The counts and the fill counters below are compact
		// atomic arrays (a few MB, resident in the caches) and the
		// increments are relaxed fetch_adds: the one accepted exception
		// to the lock free rule of the algorithm, because every atomic
		// free parallel variant of these passes measured slower (the per
		// body histograms pay more in join traffic than the count
		// itself, the vertex partitions re-scan the triangle array,
		// the bucketed scatters fault in hundreds of MB of temporaries).
		// The mesh order keeps the fetch_adds effectively uncontended:
		// every thread sweeps its own band of vertices and only the band
		// boundaries share lines. The value initialization of the atomic
		// array zeroes the counts
		ScalableVector<std::atomic<u_int>> vertexRefCounts(vertexCount);
		tbb::parallel_for(size_t(0), liveTriangleCount, [&](size_t i) {
			const auto &vFlip = triangleFlip[i].v;
			vertexRefCounts[vFlip[0]].fetch_add(1, std::memory_order_relaxed);
			vertexRefCounts[vFlip[1]].fetch_add(1, std::memory_order_relaxed);
			vertexRefCounts[vFlip[2]].fetch_add(1, std::memory_order_relaxed);
		});

		// Prefix sum of the reference counts and write back of the
		// vertex fields
		//
		// The scan is parallel: the final pass of tbb::parallel_scan
		// carries the true prefix, so the written starts are exactly
		// the ones of the sequential scan. The count and fill passes
		// are parallel too: their relaxed fetch_adds ride the mesh
		// order (every thread sweeps its own band of vertices, the
		// lines of the other bands are never touched), and the joins
		// of their parallel_for invocations carry the happens before
		// edges the next pass reads through
		ScalableVector<u_int> vertexRefStarts(vertexCount);
		{
			class VertexRefStartScan {
				Simplify &mesh;
				ScalableVector<u_int> &refStarts;
				const ScalableVector<std::atomic<u_int>> &refCounts;
				size_t tstart;

			public:
				VertexRefStartScan(Simplify &p_mesh,
						ScalableVector<u_int> &p_refStarts,
						const ScalableVector<std::atomic<u_int>> &p_refCounts)
					: mesh(p_mesh), refStarts(p_refStarts),
					  refCounts(p_refCounts), tstart(0) { }
				VertexRefStartScan(VertexRefStartScan &other, tbb::split)
					: mesh(other.mesh), refStarts(other.refStarts),
					  refCounts(other.refCounts), tstart(0) { }

				void operator()(const tbb::blocked_range<size_t> &range, tbb::pre_scan_tag) {
					for (size_t i = range.begin(); i < range.end(); ++i)
						tstart += refCounts[i].load(std::memory_order_relaxed);
				}

				void operator()(const tbb::blocked_range<size_t> &range, tbb::final_scan_tag) {
					for (size_t i = range.begin(); i < range.end(); ++i) {
						const u_int count = refCounts[i].load(std::memory_order_relaxed);

						refStarts[i] = u_int(tstart);
						mesh.vertexTstart[i] = u_int(tstart);
						mesh.vertexTcount[i] = count;

						tstart += count;
					}
				}

				void reverse_join(VertexRefStartScan &rhs) {
					tstart += rhs.tstart;
				}

				void assign(VertexRefStartScan &rhs) {
					tstart = rhs.tstart;
				}
			};

			VertexRefStartScan startScan(*this, vertexRefStarts, vertexRefCounts);
			tbb::parallel_scan(tbb::blocked_range<size_t>(0, vertexCount, 16384), startScan);
		}

		// Write the references: the slot of a corner is the start of its
		// vertex plus the number of the corners already arrived there (a
		// relaxed fetch_add on a zero initialized atomic counter: the
		// value initialization of the atomic array is the counter reset).
		// The arrival order is arbitrary, so the segment of a vertex is
		// scrambled until the canonical sort below
		const size_t refCount = liveTriangleCount * 3;
		refTid.resize(refCount);
		refTvertex.resize(refCount);
		{
			ScalableVector<std::atomic<u_int>> vertexRefCounters(vertexCount);
			tbb::parallel_for(size_t(0), liveTriangleCount, [&](size_t i) {
				for (size_t j = 0; j < 3; ++j) {
					const u_int v = triangleFlip[i].v[j];
					const u_int slot = vertexRefStarts[v] +
						vertexRefCounters[v].fetch_add(1, std::memory_order_relaxed);

					refTid[slot] = u_int(i);
					refTvertex[slot] = u_int(j);
				}
			});

			// The per vertex canonical sort: every vertex sorts its own
			// segment of the (tid, corner) pairs back into the ascending
			// order of the serial fill. The pairs are unique, so the sorted
			// segments are byte identical to the ones of the serial build and
			// every reader of the stars (the quadric accumulation of the
			// initialization, the relation walks of the drain) sees exactly
			// the same lists. The segments hold a handful of entries (the
			// average vertex carries six triangles), the writes are
			// disjoint, no atomic is needed
			tbb::parallel_for(size_t(0), vertexCount, [&](size_t v) {
				const size_t tstart = vertexTstart[v];
				const size_t tcount = vertexTcount[v];

				for (size_t k = 1; k < tcount; ++k) {
					const u_int tid = refTid[tstart + k];
					const u_int tvertex = refTvertex[tstart + k];

					size_t j = k;
					while (j > 0) {
						const u_int prevTid = refTid[tstart + j - 1];
						const u_int prevTvertex = refTvertex[tstart + j - 1];

						if ((prevTid < tid) ||
							((prevTid == tid) && (prevTvertex <= tvertex)))
							break;

						refTid[tstart + j] = prevTid;
						refTvertex[tstart + j] = prevTvertex;
						--j;
					}

					refTid[tstart + j] = tid;
					refTvertex[tstart + j] = tvertex;
				}
			});
		}

		// The rebuild resets the garbage accounting: the reference
		// list is clean and the deleted triangles are compacted away
		staleRefCount = 0;
		uncompactedDeletions = 0;
		rebuildLiveTriangleCount = liveTriangleCount;
		}

		// Init Quadrics by Plane & Edge Errors
		//
		// Required at the beginning (iteration == 0), after the reference
		// build (the vertex-centric accumulation below walks the stars)
		//
		// The geometry normals are computed by a parallel triangle pass
		// (each triangle writes its own slot), then the quadric
		// accumulation is vertex-centric: every vertex sums the plane
		// quadrics of the triangles of its own star, a parallel pass over
		// the vertices where each one writes only its own record (the
		// triangle sweep would scatter over the shared vertices and
		// race). The star of a vertex lists its triangles in ascending
		// order, the same order the serial triangle sweep would add
		// them, so the accumulation rounds identically; only the
		// compilation context of the geometry normals differs (FMA
		// contraction is context dependent), which shifts the last bits
		// of the normals and with them the simplification decisions -
		// the accepted re-baseline of this change
		//
		// The edge error pass is where the time goes: it is parallel
		// (the writes are disjoint and the screen projections are
		// precomputed before the mesh update, a lazily computed
		// projection would be written by several threads at once)
		if (iteration == 0) {
			// The triangle geometry normals
			tbb::parallel_for(size_t(0), liveTriangleCount, [&](size_t i) {
					auto &triFlip = triangleFlip[i];
					const u_int iv0 = triFlip.v[0];
					const u_int iv1 = triFlip.v[1];
					const u_int iv2 = triFlip.v[2];

				const Point &p0 = vertexP[iv0];
					triFlip.geometryN = Normal(Normalize(Cross(vertexP[iv1] - p0, vertexP[iv2] - p0)));
			});

			// The plane quadric accumulation, one vertex at a time
			tbb::parallel_for(size_t(0), vertexCount, [&](size_t v) {
				SymmetricMatrix q(0.0);

				const u_int tstart = vertexTstart[v];
				const u_int tcount = vertexTcount[v];
				for (size_t k = 0; k < tcount; ++k) {
					const size_t tid = refTid[tstart + k];
					const auto &triFlip = triangleFlip[tid];
					const Normal &geometryN = triFlip.geometryN;

					// It doesn't matter what vertex I use here because the
					// triangle plane will pass for all 3
					const Point &p0 = vertexP[triFlip.v[0]];
					const SymmetricMatrix sm(geometryN.x, geometryN.y, geometryN.z,
							-Dot(Vector(geometryN), Vector(p0)));
					q += sm;
				}

				vertexQ[v] = q;
			});

			tbb::parallel_for(size_t(0), liveTriangleCount, [&](size_t i) {
				UpdateTriangleError(i);
			});
		}

		// Identify boundary : vertices[].border=0,1
		//
		// Required at the beginning (iteration == 0)
		//
		// Parallel per vertex: the identification reads only the star of
		// the vertex and stores true in the border flag of its link
		// vertices, a one byte idempotent write that loses no update
		// when several threads store it at once. The zeroing is a
		// separate pass: it must be complete before any flag is set
		if (iteration == 0) {
			tbb::parallel_for(size_t(0), vertexCount, [this](size_t i) {
				vertexBorder[i] = false;
			});

			tbb::parallel_for(tbb::blocked_range<size_t>(0, vertexCount, 16384),
				[&](const tbb::blocked_range<size_t> &r) {
					// Reused across the vertices of the range: the clear
					// is just a size reset, no reallocation
					ScalableVector<u_int> vcount, vids;
					for (size_t i = r.begin(); i < r.end(); ++i) {
						// The distinct link vertices of a star are the
						// vertex itself plus at most two per triangle
						// of the star, so the bound is exact and the
						// push backs below never reallocate (a reserve
						// under the capacity reached by a bigger star
						// is a no op)
						vcount.clear();
						vids.clear();
						vcount.reserve(2 * vertexTcount[i] + 1);
						vids.reserve(2 * vertexTcount[i] + 1);

						for (size_t j = 0; j < vertexTcount[i]; ++j) {
							const size_t tid = refTid[vertexTstart[i] + j];

							for (size_t k = 0; k < 3; ++k) {
								size_t ofs = 0;
								u_int id = triangleFlip[tid].v[k];

								while (ofs < vcount.size()) {
									if (vids[ofs] == id)
										break;

									ofs++;
								}

								if (ofs == vcount.size()) {
									vcount.push_back(1);
									vids.push_back(id);
								} else
									vcount[ofs]++;
							}
						}

						for (size_t j = 0; j < vcount.size(); ++j) {
							if (vcount[j] == 1)
								vertexBorder[vids[j]] = true;
						}
					}
				});
		}

		// Clear dirty flag
		tbb::parallel_for(size_t(0), liveTriangleCount, [&](size_t i) {
			triangleDirty[i] = false;
		});

		return !rebuildRefs;
	}  // UpdateMesh

	// Error between vertex and Quadric, evaluated for the 3 points at
	// once: the evaluations are independent and share the same quadric
	// coefficients, so they are processed in SIMD lanes (one point per
	// lane, the 4th lane is padding). Each lane evaluates the same
	// expression as the original scalar version.
	std::array<float, 3> VertexError(const SymmetricMatrix &q,
			const Point &p1, const Point &p2, const Point &p3) const {
		// Pack the point coordinates by component, padded to the SIMD width
		alignas(16) float x[4] = { p1.x, p2.x, p3.x, 0.f };
		alignas(16) float y[4] = { p1.y, p2.y, p3.y, 0.f };
		alignas(16) float z[4] = { p1.z, p2.z, p3.z, 0.f };
		alignas(16) float e[4] = { 0.f, 0.f, 0.f, 0.f };

		for (size_t k = 0; k < 4; ++k) {
			const float xv = x[k], yv = y[k], zv = z[k];
			constexpr std::array<float, 10> constfactors {
				1.f, 2.f, 2.f, 2.f, 1.f, 2.f, 2.f, 1.f, 2.f, 1.f
			};
			const std::array<float, 10> coefs1 {
				xv, xv, xv, xv, yv, yv, yv, zv, zv, 1.0f
			};
			const std::array<float, 10> coefs2 {
				xv, yv, zv, 1.f, yv, zv, 1.f, zv, 1.f, 1.f
			};

			//e[k] =
						//q[0] * xv * xv
				//+ 2.f * q[1] * xv * yv
				//+ 2.f * q[2] * xv * zv
				//+ 2.f * q[3] * xv
				//+		q[4] * yv * yv
				//+ 2.f * q[5] * yv * zv
				//+ 2.f * q[6] * yv
				//+       q[7] * zv * zv
				//+ 2.f * q[8] * zv
				//+		q[9];
			for (size_t i = 0; i != 10; ++i) e[k] += constfactors[i] * q[i] * coefs1[i] * coefs2[i];
		}

		return { e[0], e[1], e[2] };
	}

	// Error for one edge. The optional results are the collapse point
	// (one of the two endpoints or their midpoint) and the index of that
	// point (0, 1 or 2), so that the point can later be reconstructed
	// from the positions without re-evaluating the quadric error
	float CalculateCollapseError(const size_t v1Index, const size_t v2Index,
			Point *pResult = nullptr, unsigned char *choiceResult = nullptr) const {
		const SymmetricMatrix q = vertexQ[v1Index] + vertexQ[v2Index];

		// Compute interpolated vertex
		const Point &p1 = vertexP[v1Index];
		const Point &p2 = vertexP[v2Index];
		const Point p3 = (p1 + p2) / 2;

		// Error can be negative, I add 1 to have screenErrorScale can than
		// work as expected
		const std::array<float, 3> errors = VertexError(q, p1, p2, p3);
		const float error1 = errors[0] + 1.f;
		const float error2 = errors[1] + 1.f;
		const float error3 = errors[2] + 1.f;

		// Frozen rule: a frozen point (shared by several submeshes) is
		// never removed nor moved. If the removed endpoint (v2Index) is
		// frozen, the edge can not collapse in this direction at all; if
		// the surviving endpoint (v1Index) is frozen, the collapse point
		// is forced to its own position (choice 0), so it never moves
		if (!vertexFrozen.empty() && vertexFrozen[v2Index]) {
			if (choiceResult)
				*choiceResult = 0;
			return std::numeric_limits<float>::infinity();
		}

		float error;
		unsigned char choice;
		if (!vertexFrozen.empty() && vertexFrozen[v1Index]) {
			error = error1;
			choice = 0;
			if (pResult)
				*pResult = p1;
		} else if (preserveBorder && vertexBorder[v1Index]) {
			error = error1;
			choice = 0;
			if (pResult)
				*pResult = p1;
		} else if (preserveBorder && vertexBorder[v2Index]) {
			error = error2;
			choice = 1;
			if (pResult)
				*pResult = p2;
		} else {
			error = std::min(error1, std::min(error2, error3));

			// The same choice as the point selection below (the last of
			// the minimal errors wins)
			choice = (error3 == error) ? 2 : ((error2 == error) ? 1 : 0);

			if (pResult) {
				if (error1 == error)
					*pResult = p1;
				if (error2 == error)
					*pResult = p2;
				if (error3 == error)
					*pResult = p3;
			}
		}

		if (choiceResult)
			*choiceResult = choice;

		// The +1 is already applied above (with the error1/2/3): it was
		// applied a second time here for a long time, and the constant
		// dominated the geometric error by orders of magnitude on
		// dense meshes (the selection then followed the screen scale
		// or the float noise instead of the geometry)
		return std::max(error, 0.f);
	}

	// Get the screen space projection (normalized coordinates) of a vertex,
	// with lazy caching. Returns false if the vertex is not visible (the
	// result is cached anyway: the camera projection is expensive).
	bool GetScreenPosition(const size_t vertexIndex, float * const x, float * const y) {
		if (vertexScreenValid[vertexIndex]) {
			*x = vertexScreenX[vertexIndex];
			*y = vertexScreenY[vertexIndex];
			return vertexScreenVisible[vertexIndex];
		}

		float px, py;
		const bool visible = camera->GetSamplePosition(vertexP[vertexIndex], &px, &py) &&
				IsValid(px) && IsValid(py);

		if (visible) {
			// Normalize
			px /= camera->filmWidth;
			py /= camera->filmHeight;
		}

		vertexScreenX[vertexIndex] = px;
		vertexScreenY[vertexIndex] = py;
		vertexScreenValid[vertexIndex] = true;
		vertexScreenVisible[vertexIndex] = visible;

		*x = px;
		*y = py;
		return visible;
	}

	// Update the collapse errors of a triangle: quadric error scaled by the
	// screen error scale (one cached camera projection per vertex instead
	// of two per edge)
	void UpdateTriangleError(const size_t tid) {
		const size_t triOffset = 3*tid;
		unsigned char choice[3];
		const auto &vFlip = triangleFlip[tid].v;
		const u_int triVertex0 = vFlip[0];
		const u_int triVertex1 = vFlip[1];
		const u_int triVertex2 = vFlip[2];
		triangleErr[triOffset+0] = CalculateCollapseError(triVertex0, triVertex1, nullptr, &choice[0]);
		triangleErr[triOffset+1] = CalculateCollapseError(triVertex1, triVertex2, nullptr, &choice[1]);
		triangleErr[triOffset+2] = CalculateCollapseError(triVertex2, triVertex0, nullptr, &choice[2]);

		// The choice of each edge travels with the error: the candidate
		// evaluation reconstructs the collapse point from it
		triangleErrChoice[tid] = static_cast<unsigned char>(choice[0] | (choice[1] << 2) | (choice[2] << 4));

		if (edgeScreenSize > 0.f) {
			const float notVisibleScale = .5f;

			float sx[3], sy[3];
			bool visible[3];
			for (size_t j = 0; j < 3; ++j) {
				visible[j] = GetScreenPosition(triangleFlip[tid].v[j], &sx[j], &sy[j]);
			}

			for (size_t j = 0; j < 3; ++j) {
				const size_t j1 = TRI_NEXT[j];

				float scale;
				if (visible[j] && visible[j1]) {
					const float edge = sqrtf(Sqr(sx[j] - sx[j1]) + Sqr(sy[j] - sy[j1]));
					scale = (edge == 0.f) ? notVisibleScale :
							std::max(edge / edgeScreenSize, notVisibleScale);
				} else
					scale = notVisibleScale;

				triangleErr[triOffset + j] *= scale;
			}
		}
	}

	// The region grid of the candidate deferral: the two partition axes,
	// the resolution along them and the coordinate transforms. The
	// bounding box of the vertices changes through the run (the collapse
	// of an extreme vertex overwrites its slot with an interior point),
	// so the grid is rebuilt at every deferral and the members below are
	// the current iteration values, shared by the two deferral paths
	size_t regionAxis1 = 0;
	size_t regionAxis2 = 0;
	size_t regionGrid1 = 0;
	size_t regionGrid2 = 0;
	float regionLo1 = 0.f, regionHi1 = 0.f;
	float regionLo2 = 0.f, regionHi2 = 0.f;
	float regionInv1 = 0.f, regionInv2 = 0.f;

	// Rebuild the region grid from the current bounding box of the
	// vertices (at the beginning of every deferral)
	void BuildRegionGrid() {
		// Bounding box of the vertices
		struct BBox {
			float lo[3], hi[3];
			BBox() {
				for (size_t a = 0; a < 3; ++a) {
					lo[a] = std::numeric_limits<float>::infinity();
					hi[a] = -std::numeric_limits<float>::infinity();
				}
			}
		};
		const BBox bbox = tbb::parallel_reduce(
			tbb::blocked_range<size_t>(0, GetVertexCount()),
			BBox(),
			[this](const tbb::blocked_range<size_t>& r, BBox init) {
				for (size_t i = r.begin(); i != r.end(); ++i) {
					const Point& p = vertexP[i];
					init.lo[0] = std::min(init.lo[0], p.x);
					init.hi[0] = std::max(init.hi[0], p.x);
					init.lo[1] = std::min(init.lo[1], p.y);
					init.hi[1] = std::max(init.hi[1], p.y);
					init.lo[2] = std::min(init.lo[2], p.z);
					init.hi[2] = std::max(init.hi[2], p.z);
				}
				return init;
			},
			[](BBox x, const BBox& y) {
				for (size_t a = 0; a < 3; ++a) {
					x.lo[a] = std::min(x.lo[a], y.lo[a]);
					x.hi[a] = std::max(x.hi[a], y.hi[a]);
				}
				return x;
			});

		// Partition along the two largest extents (e.g. the plane of a
		// terrain like mesh, never its displacement axis)
		const float ext[3] = { bbox.hi[0] - bbox.lo[0], bbox.hi[1] - bbox.lo[1],
				bbox.hi[2] - bbox.lo[2] };
		size_t axis1 = 0;
		for (size_t a = 1; a < 3; ++a)
			if (ext[a] > ext[axis1])
				axis1 = a;
		size_t axis2 = (axis1 + 1) % 3;
		if (ext[(axis1 + 2) % 3] > ext[axis2])
			axis2 = (axis1 + 2) % 3;

		size_t grid1 = static_cast<size_t>(std::round(std::sqrt(
				static_cast<double>(regionTarget) * ext[axis1] / std::max(ext[axis2], 1e-30f))));
		grid1 = std::max<size_t>(1, std::min(grid1, regionTarget));
		const size_t grid2 = std::max<size_t>(1, regionTarget / grid1);

		const float lo1 = bbox.lo[axis1], hi1 = bbox.hi[axis1];
		const float lo2 = bbox.lo[axis2], hi2 = bbox.hi[axis2];
		const float inv1 = grid1 > 1 ? static_cast<float>(grid1) / std::max(hi1 - lo1, 1e-30f) : 0.f;
		const float inv2 = grid2 > 1 ? static_cast<float>(grid2) / std::max(hi2 - lo2, 1e-30f) : 0.f;

		regionAxis1 = axis1;
		regionAxis2 = axis2;
		regionGrid1 = grid1;
		regionGrid2 = grid2;
		regionLo1 = lo1;
		regionHi1 = hi1;
		regionLo2 = lo2;
		regionHi2 = hi2;
		regionInv1 = inv1;
		regionInv2 = inv2;
	}

	// The region of a vertex: the grid cell of its position, the same
	// arithmetic for the global pass and the star walk of the deferral.
	// The intermediate values are volatile: the rounding of every step
	// is then part of the observable behavior, so no compilation
	// context (a vectorized build loop, a scalar star walk) can fuse
	// the operations differently and shift a borderline vertex to the
	// neighboring cell
	u_int RegionOfVertex(const size_t v) const {
		const Point& p = vertexP[v];
		const float c1 = (regionAxis1 == 0) ? p.x : (regionAxis1 == 1) ? p.y : p.z;
		const float c2 = (regionAxis2 == 0) ? p.x : (regionAxis2 == 1) ? p.y : p.z;
		volatile float d1 = c1 - regionLo1;
		volatile float d2 = c2 - regionLo2;
		volatile float m1 = d1 * regionInv1;
		volatile float m2 = d2 * regionInv2;
		const float n1 = m1;
		const float n2 = m2;
		size_t i1 = static_cast<size_t>(std::max(0.f, n1));
		size_t i2 = static_cast<size_t>(std::max(0.f, n2));
		i1 = std::min(i1, regionGrid1 - 1);
		i2 = std::min(i2, regionGrid2 - 1);
		return static_cast<u_int>(i1 * regionGrid2 + i2);
	}

	// Defers the region boundary candidates, to break the giant closures.
	//
	// The closures are the connected components of the conflict graph and,
	// as soon as the candidates cover the mesh, the components percolate: a
	// single giant closure holds nearly all the candidates (measured: up to
	// 95%) and its mandatory serial processing pins the whole parallel
	// phase. Dropping candidates by error does not break it: every triangle
	// bucket is a clique, so the conflict graph keeps alternate paths
	// through every error band. Only a geometric cut disconnects it.
	//
	// The vertices are therefore partitioned into a grid of regions (over
	// the two largest bounding box extents) and a candidate is deferred iff
	// a triangle of its endpoint stars spans several regions. All the star
	// triangles of a kept candidate are then single region (otherwise it
	// would be deferred) and they all contain the first endpoint (the
	// candidate triangle contains both), so they all lie in the region of
	// its two endpoints: two kept candidates of different regions can never
	// share a bucket triangle, the closures computed on the kept candidates
	// are confined to the regions, and the disjointness invariant of the
	// parallel processing is preserved. The closures can still share
	// vertices (read only), like before.
	//
	// The deferred candidates are moved to their own list and processed
	// as a second wave of the same iteration: a candidate whose
	// neighborhood keeps region spanning triangles is re-deferred at
	// every iteration, so giving the strip back to the next iteration
	// would freeze it at its initial density (a visible strip along
	// the region grid). The measured strip is 1-3% of the candidates
	// per iteration. The deferral is applied after the candidate
	// selection, so the deferred candidates consume their share of the
	// selection.
	//
	// Deterministic: the regions are a pure function of the vertex
	// positions (the bounding box reduction is schedule independent).
	// The decisions differ from the non deferred version, though (the
	// deferred collapses happen in the second wave, after the region
	// confined ones).
	//
	// Returns the number of deferred candidates (0 also when the
	// deferral is skipped), compacts the kept candidates in place
	// keeping the error order, and moves the deferred strip to the
	// given list (cleared first), also in error order
	size_t DeferBoundaryCandidates(ScalableVector<SimplifyRef>& candidates,
			ScalableVector<SimplifyRef>& strip) {
		strip.clear();

		const size_t candidateCount = candidates.size();
		if (candidateCount < minKeptCandidates)
			return 0;

		// The region grid of the current mesh state (the bounding box
		// changes with the collapses of the previous iterations)
		BuildRegionGrid();

		// The deferral test of a candidate: it is deferred iff one of its
		// endpoints is seam adjacent, i.e. iff one of the triangles of one
		// of the endpoint stars spans several regions of the grid (built
		// once for the whole run, see BuildRegionGrid). With few
		// candidates against the mesh - the drain - the test walks the two
		// stars: the only seam flags the global pass would produce that a
		// candidate ever reads are the ones of its endpoints, and those
		// come exactly from the triangles of the stars. With many
		// candidates - the production - the walk would visit the mesh
		// several times over: the global pass (the per vertex regions and
		// one sweep marking the seam adjacency of the spanning triangles)
		// is cheaper. Both paths test the same predicate through the same
		// region function, and the switch depends only on the candidate
		// and triangle counts, so the outcome is deterministic
		ScalableVector<unsigned char> deferred(candidateCount, 0);
		if (candidateCount * 25 < GetTriangleCount()) {
			// Walk the star of one endpoint: the star of a live vertex
			// carries only its live triangles, the deleted slots are
			// skipped through their flags
			const auto seamAdjacentStar = [this](const size_t v) {
				const u_int tstart = vertexTstart[v];
				const u_int tcount = vertexTcount[v];
				for (size_t k = 0; k < tcount; ++k) {
					const size_t t = refTid[tstart + k];
					if (triangleDeleted[t])
						continue;

					const auto &vFlip = triangleFlip[t].v;
					const u_int r0 = RegionOfVertex(vFlip[0]);
					const u_int r1 = RegionOfVertex(vFlip[1]);
					const u_int r2 = RegionOfVertex(vFlip[2]);
					if ((r0 != r1) || (r1 != r2))
						return true;
				}
				return false;
			};

			tbb::parallel_for(size_t(0), candidateCount, [&](size_t i) {
				const size_t tid = candidates[i].tid;
				const size_t tvertex = candidates[i].tvertex;
				const auto &vFlip = triangleFlip[tid].v;
				deferred[i] = seamAdjacentStar(vFlip[tvertex]) ||
						seamAdjacentStar(vFlip[TRI_NEXT[tvertex]]);
			});
		} else {
			ScalableVector<u_int> regionOfVertex(GetVertexCount());
			tbb::parallel_for(size_t(0), GetVertexCount(), [&](size_t i) {
				regionOfVertex[i] = RegionOfVertex(i);
			});

			// The vertices of the triangles spanning several regions are
			// seam adjacent: marked with idempotent one byte writes, like
			// the border identification (several threads can store 1 in
			// the flag of a shared vertex, no update is lost). The
			// spanning triangles are rare (they only cut the regions
			// apart), so the pass streams the triangles and rarely writes
			ScalableVector<unsigned char> seamAdjacentVertex(GetVertexCount(), 0);
			tbb::parallel_for(size_t(0), GetTriangleCount(), [&](size_t t) {
				// A triangle deleted by a deferred compaction spans no
				// region: it would mark its vertices seam adjacent and
				// defer candidates the compacted mesh would keep
				if (triangleDeleted[t])
					return;

				const auto &vFlip = triangleFlip[t].v;
				const u_int r0 = regionOfVertex[vFlip[0]];
				const u_int r1 = regionOfVertex[vFlip[1]];
				const u_int r2 = regionOfVertex[vFlip[2]];
				if ((r0 != r1) || (r1 != r2)) {
					seamAdjacentVertex[vFlip[0]] = 1;
					seamAdjacentVertex[vFlip[1]] = 1;
					seamAdjacentVertex[vFlip[2]] = 1;
				}
			});

			// A candidate is deferred iff one of its endpoints is seam
			// adjacent: two byte loads per candidate instead of the walk
			// of the two stars
			tbb::parallel_for(size_t(0), candidateCount, [&](size_t i) {
				const size_t tid = candidates[i].tid;
				const size_t tvertex = candidates[i].tvertex;
				const auto &vFlip = triangleFlip[tid].v;
				deferred[i] = seamAdjacentVertex[vFlip[tvertex]] ||
						seamAdjacentVertex[vFlip[TRI_NEXT[tvertex]]];
			});
		}

		// Skip the deferral when it would leave too few candidates
		size_t keptCount = 0;
		for (size_t i = 0; i < candidateCount; ++i)
			keptCount += 1u - deferred[i];
		if (keptCount < minKeptCandidates)
			return 0;

		// Compact the kept candidates in place and move the strip out,
		// both keeping the error order
		size_t keptIndex = 0;
		for (size_t i = 0; i < candidateCount; ++i) {
			if (deferred[i])
				strip.push_back(candidates[i]);
			else
				candidates[keptIndex++] = candidates[i];
		}
		candidates.resize(keptIndex);

		return candidateCount - keptIndex;
	}

	// Merge the appended star segments of a collapse wave into the
	// reference base: the walks of the next phase read the merged
	// layout with the same two segment arithmetic (the base including
	// the appends, plus the fresh per body tails of that wave). The
	// blocks of the split bodies land in the reduce join order: the
	// merged layout varies with the scheduling, but the walks are
	// order independent (an OR over the star), so the decisions are
	// identical run after run
	void MergeRefAppends(const size_t waveDeletedTriangles) {
		size_t appendTotal = 0;
		for (const auto& block : iterationRefAppends)
			appendTotal += block.refsTail.size();

		const size_t baseSize = refTid.size();
		refTid.resize(baseSize + appendTotal);
		refTvertex.resize(baseSize + appendTotal);

		size_t offset = 0;
		for (auto& block : iterationRefAppends) {
			for (size_t k = 0; k < block.refsTail.size(); ++k) {
				refTid[baseSize + offset + k] = block.refsTail[k].tid;
				refTvertex[baseSize + offset + k] = block.refsTail[k].tvertex;
			}
			// The repointed starts of the welded vertices were
			// relative to their own body tail: rewrite them into
			// the merged layout
			for (const auto& append : block.refAppends)
				vertexTstart[append.vertex] =
					u_int(baseSize + offset + append.tailStart);

			// The screen projection recompute list of the wave
			phaseMovedVertices.insert(phaseMovedVertices.end(),
					block.movedVertices.begin(), block.movedVertices.end());

			// The record invalidation list of the wave (the
			// re-evaluation list of the next iteration)
			phaseTouchedTriangles.insert(phaseTouchedTriangles.end(),
					block.touchedTriangles.begin(), block.touchedTriangles.end());

			offset += block.refsTail.size();
		}
		iterationRefAppends.clear();

		// The garbage accounting: the appended segments supersede
		// roughly one old entry each and every deleted triangle
		// orphans its three base entries (the accounting is per wave:
		// the deletions of the wave are counted once, by its own
		// merge)
		staleRefCount += appendTotal + 3 * waveDeletedTriangles;
		uncompactedDeletions += waveDeletedTriangles;
	}

	// Computes candidate closures (connected components in the conflict graph)
	//
	// Two candidates conflict (i.e. their collapses are not independent) iff
	// a triangle references an endpoint of both edges: everything a collapse
	// touches (CollapseEdge) is the vertex record of its first endpoint and
	// the records of the triangles referencing either endpoint, so two
	// collapses with no such common triangle read and write disjoint data and
	// commute (either order gives the same result). This includes the shared
	// endpoint case (the triangles around the shared vertex are common).
	//
	// The closures are computed through an equivalent relation over the
	// vertices, instead of the conflict relation itself (whose graph
	// percolates: chaining its edges directly costs hundreds of millions
	// of relations):
	//
	//   Two vertices are linked iff a triangle references both and both
	//   carry at least one candidate. The closure of a candidate is the
	//   candidate union of the connected component holding its endpoints.
	//
	//   (=>) If candidates i and j conflict, a triangle references an
	//   endpoint x of i and an endpoint y of j; both vertices carry a
	//   candidate (i and j themselves), so the triangle links x and y
	//   and i, j land in the same component.
	//
	//   (<=) If an endpoint x of i and an endpoint y of j are connected
	//   through linked vertices x = v0, ..., vk = y, every vi carries a
	//   candidate: one candidate per intermediate vertex builds a
	//   conflict chain from i to j (the link triangle of each hop
	//   references an endpoint of the candidates at both hop vertices),
	//   so i and j are also in the same closure of the conflict relation.
	//
	// The two relations therefore partition the candidates identically.
	// Degenerate cases are included: the two endpoints of a candidate
	// are linked by its own triangle, candidates sharing a vertex are
	// linked by any triangle around the shared vertex, and a degenerate
	// triangle just links its (possibly repeated) candidate bearing
	// corners.
	//
	// The links are generated per triangle (at most two per triangle:
	// the first candidate bearing corner linked with the other bearing
	// ones), over the candidate bearing vertices compacted into a dense
	// index, by the parallel Union-Find of GroupByEquivalence (the
	// ranges iterate the triangles, the elements are the compacted
	// vertices). The closures are gathered from the candidate lists of
	// the member vertices, conflict free (the components are disjoint),
	// sorted by candidate index (the greedy processing order) and
	// deduplicated (a candidate is listed once per endpoint vertex,
	// both in the same component).
	//
	// Note: the resulting closures have disjoint triangle sets, so they can
	// be processed in parallel, but they can still share vertices (read
	// only). The screen space caches are precomputed for that reason: the
	// lazy cache writes would otherwise race on the shared vertices.
	ScalableVector<ScalableVector<u_int>> ComputeCandidateClosures(const ScalableVector<SimplifyRef>& candidates) {
		const size_t candidateCount = candidates.size();
		if (candidateCount == 0) {
			return {};
		}
		const size_t vertexCount = GetVertexCount();

		// The full candidate vertex map of the production path below: it
		// stays empty on the drain path, which fills the persistent
		// sparse member instead. The closure building at the end reads
		// through the candidateVertexMapPtr
		ScalableVector<u_int> candVertexOfVertex;
		const ScalableVector<u_int> *candidateVertexMapPtr = nullptr;
		size_t candVertexCount;
		equiv::Classes classes;

		// With few candidates against the mesh - the drain - the
		// conflict graph is built from the stars of the candidate
		// bearing vertices: a triangle links two candidate bearing
		// corners only if it is in the star of both, so the walks visit
		// every linking triangle (a triangle bearing several candidates
		// is visited once per bearing corner: the repeated relations
		// are no ops for the Union-Find). The dense indices come from
		// the sorted endpoint list instead of the flag, scan and
		// scatter machinery - the ranks are the same ones the global
		// path assigns in ascending vertex order, so the two paths
		// number the candidate bearing vertices identically and the
		// switch is decided by the counts alone. With many candidates -
		// the production - the walks would cost several passes over
		// the mesh: the global machinery below is cheaper
		if (candidateCount * 25 < vertexCount) {
			// The endpoints of the candidates, sorted
			ScalableVector<u_int> endpoints(candidateCount * 2);
			tbb::parallel_for(size_t(0), candidateCount, [&](size_t i) {
				const size_t triOffset = 3*candidates[i].tid;
				const auto &vFlip = triangleFlip[candidates[i].tid].v;
				endpoints[2*i] = vFlip[candidates[i].tvertex];
				endpoints[2*i + 1] = vFlip[TRI_NEXT[candidates[i].tvertex]];
			});
			tbb::parallel_sort(endpoints.begin(), endpoints.end());

			// The persistent candidate vertex map, sparse: only the
			// current endpoints are set - the entries of the previous
			// call are cleared through the saved list - because the star
			// walks below read the map at every corner of their
			// triangles and must see NULL_INDEX everywhere else
			if (candVertexOfVertexSparse.size() != vertexCount)
				candVertexOfVertexSparse.resize(vertexCount, NULL_INDEX);
			for (const u_int v : candVertexSet)
				candVertexOfVertexSparse[v] = NULL_INDEX;

			// The unique endpoints, compacted in place into the sorted
			// array: the dense indices are assigned and the array
			// becomes the inverse map
			size_t uniqueCount = 0;
			for (size_t i = 0; i < endpoints.size(); ++i) {
				if ((i == 0) || (endpoints[i] != endpoints[i - 1])) {
					candVertexOfVertexSparse[endpoints[i]] = static_cast<u_int>(uniqueCount);
					endpoints[uniqueCount++] = endpoints[i];
				}
			}
			endpoints.resize(uniqueCount);

			// The saved endpoint set, cleared at the next call
			candVertexSet = endpoints;

			// Relation generator over the candidate bearing vertices
			// [r1, r2): the star of each endpoint is walked and every
			// live triangle of the star gets the same corner scan as the
			// global generator below. The walks read the merged
			// reference base only: the waves merge their star segments
			// before the next closure computation (see the iteration
			// loop)
			auto relationGenerator =
				[this, &endpoints](size_t r1, size_t r2) -> ScalableVector<equiv::Relation> {
					ScalableVector<equiv::Relation> relations;
					for (size_t r = r1; r < r2; ++r) {
						const u_int tstart = vertexTstart[endpoints[r]];
						const u_int tcount = vertexTcount[endpoints[r]];
						for (size_t k = 0; k < tcount; ++k) {
							const size_t t = refTid[tstart + k];
							if (triangleDeleted[t])
								continue;

							u_int link = NULL_INDEX;
							for (size_t j = 0; j < 3; ++j) {
								const u_int cv = candVertexOfVertexSparse[triangleFlip[t].v[j]];
								if (cv == NULL_INDEX)
									continue;
								if (link == NULL_INDEX)
									link = cv;
								else if (cv != link)
									relations.emplace_back(link, cv);
							}
						}
					}
					return relations;
				};

			// Group the linked vertices with the parallel Union-Find
			// (the same call as the global path below: the iteration
			// space is the candidate bearing vertices here, the
			// triangles there)
			classes = equiv::GroupByEquivalence(uniqueCount, uniqueCount,
					equiv::RelationFunction(relationGenerator));
			candidateVertexMapPtr = &candVertexOfVertexSparse;
			candVertexCount = uniqueCount;
		} else {
			// Candidate bearing vertices: a vertex carries a candidate iff
			// it is the endpoint of one. The flags are marked by the
			// candidates themselves with idempotent one byte writes (several
			// candidates can share an endpoint, so several threads can store
			// 1 in the flag of the same vertex: no update is lost). The
			// relation generator and the closure building below only need
			// this bearing test and the dense index: the vertex -> candidates
			// lists of the previous CSR (a serial count, prefix sum and
			// fill, plus a tid -> candidate map) were only read by the
			// closure gathering, which now scatters the candidates directly
			// (sorted and deduplicated by construction)

			ScalableVector<unsigned char> vertexHasCandidate(vertexCount, 0);
			tbb::parallel_for(size_t(0), candidateCount, [&](size_t i) {
				const auto &vFlip = triangleFlip[candidates[i].tid].v;
				vertexHasCandidate[vFlip[candidates[i].tvertex]] = 1;
				vertexHasCandidate[vFlip[TRI_NEXT[candidates[i].tvertex]]] = 1;
			});

			// Candidate bearing vertices (a vertex carries a candidate iff
			// it is the endpoint of one), compacted into a dense index: the
			// elements of the vertex relation above
			//
			// The compaction is the flag + prefix + scatter pattern, without
			// any atomic: the dense index of a flagged vertex is the count of
			// the flagged vertices before it, computed by tbb::parallel_scan
			// (its final pass carries the true prefix, so its writes
			// reproduce the serial running count and the dense indices are
			// assigned in ascending vertex order), and the inverse array is
			// filled by a disjoint scatter (a flagged vertex writes only its
			// own dense slot)
			candVertexOfVertex.resize(vertexCount, NULL_INDEX);

			// Dense index scan: the final pass writes the dense index of each
			// flagged vertex, the pre pass only accumulates the counts
			// (without any write)
			class VertexDenseIndexScan {
				ScalableVector<u_int> &denseIndexOfVertex;
				const ScalableVector<unsigned char> &hasCandidate;
				size_t count;

			public:
				VertexDenseIndexScan(ScalableVector<u_int> &p_denseIndexOfVertex,
						const ScalableVector<unsigned char> &p_hasCandidate)
					: denseIndexOfVertex(p_denseIndexOfVertex),
					  hasCandidate(p_hasCandidate),
					  count(0) { }
				VertexDenseIndexScan(VertexDenseIndexScan &other, tbb::split)
					: denseIndexOfVertex(other.denseIndexOfVertex),
					  hasCandidate(other.hasCandidate),
					  count(0) { }

				void operator()(const tbb::blocked_range<size_t> &range, tbb::pre_scan_tag) {
					for (size_t v = range.begin(); v < range.end(); ++v)
						count += hasCandidate[v];
				}

				void operator()(const tbb::blocked_range<size_t> &range, tbb::final_scan_tag) {
					for (size_t v = range.begin(); v < range.end(); ++v) {
						if (hasCandidate[v])
							denseIndexOfVertex[v] = static_cast<u_int>(count++);
					}
				}

				void reverse_join(VertexDenseIndexScan &rhs) {
					count += rhs.count;
				}

				void assign(VertexDenseIndexScan &rhs) {
					count = rhs.count;
				}

				size_t getCount() const {
					return count;
				}
			};

			VertexDenseIndexScan denseIndexScan(candVertexOfVertex, vertexHasCandidate);
			tbb::parallel_scan(tbb::blocked_range<size_t>(0, vertexCount, 16384), denseIndexScan);

			// Inverse mapping: disjoint scatter
			ScalableVector<u_int> vertexOfCandVertex(denseIndexScan.getCount());
			tbb::parallel_for(size_t(0), vertexCount, [&](size_t v) {
				const u_int denseIndexOfVertex = candVertexOfVertex[v];
				if (denseIndexOfVertex != NULL_INDEX)
					vertexOfCandVertex[denseIndexOfVertex] = static_cast<u_int>(v);
			});
			candVertexCount = vertexOfCandVertex.size();

			// Relation generator over the triangles [r1, r2): link the first
			// candidate bearing corner of each triangle with the other bearing
			// ones (at most two links; a repeated corner carries the same
			// compacted vertex and would link with itself, a no op skipped)
			auto relationGenerator =
				[this, &candVertexOfVertex]
					(size_t r1, size_t r2) -> ScalableVector<equiv::Relation> {
				// Scalable allocator: allocated per chunk, inside the parallel
				// evaluation of the generator, consumed once by the Union-Find
				// (no caching expected)
				ScalableVector<equiv::Relation> relations;
				for (size_t t = r1; t < r2; ++t) {
					// A triangle deleted by a deferred compaction links no
					// vertices: it would merge closures the compacted mesh
					// keeps apart
					if (triangleDeleted[t])
						continue;

					u_int link = NULL_INDEX;
					for (size_t j = 0; j < 3; ++j) {
						const u_int cv = candVertexOfVertex[triangleFlip[t].v[j]];
						if (cv == NULL_INDEX)
							continue;
						if (link == NULL_INDEX)
							link = cv;
						else if (cv != link)
							relations.emplace_back(link, cv);
					}
				}
				return relations;
			};

			// Group the linked vertices with the parallel Union-Find. The
			// generator is evaluated in parallel by GroupByEquivalence:
			// relations are generated and united in the same parallel_reduce
			// pass, without materializing a full relations vector. The ranges
			// iterate the triangles, the elements are the candidate bearing
			// vertices.
			classes = equiv::GroupByEquivalence(candVertexCount, GetTriangleCount(),
					equiv::RelationFunction(relationGenerator));
			candidateVertexMapPtr = &candVertexOfVertex;
		}
		const ScalableVector<u_int> &candidateVertexMap = *candidateVertexMapPtr;

		// Build the closures by scattering the candidates in ascending
		// index order (the greedy processing order): the closure of a
		// candidate is the component of its endpoints (the relation
		// generator links the two candidate bearing corners of the
		// candidate triangle, so both endpoints are in the same
		// component), and a candidate is scattered exactly once. Every
		// closure therefore receives its candidates already sorted and
		// deduplicated - the previous gather collected them from the
		// vertex lists (once per endpoint vertex) and sorted and
		// deduplicated the result
		ScalableVector<u_int> closureOfCandVertex(candVertexCount);
		tbb::parallel_for(size_t(0), classes.size(), [&](size_t c) {
			for (const size_t cv : classes[c])
				closureOfCandVertex[cv] = static_cast<u_int>(c);
		});

		ScalableVector<u_int> closureOfCandidate(candidateCount);
		tbb::parallel_for(size_t(0), candidateCount, [&](size_t i) {
			const u_int v = triangleFlip[candidates[i].tid].v[candidates[i].tvertex];
			closureOfCandidate[i] = closureOfCandVertex[candidateVertexMap[v]];
		});

		// The histogram over the closures and the scatter itself run
		// with the fixed chunk boundary pattern (count, prefix,
		// disjoint scatter): the chunks count their candidates into
		// their own histograms, the per closure cross chunk prefix
		// turns the counts into disjoint slot ranges, and the chunks
		// scatter their candidates there - a chunk writes only its own
		// ranges, the cursors never race. The chunks cover ascending
		// candidate ranges and scatter in ascending order, so every
		// closure receives its candidates exactly as the serial scatter
		// emitted them: no atomic and no post sort, in spite of the
		// accepted relaxation (the closure domain is small, the chunk
		// histogram matrix stays in the MBs where the same matrix over
		// the vertices would be GBs). The small batches of the drain
		// fall back to a single chunk: the very serial scatter of
		// before, without the machinery
		const size_t closureCount = classes.size();
		ScalableVector<u_int> closureStart(closureCount + 1, 0);

		// The chunk count: the single chunk fallback keeps the small
		// batches (the drain and the region boundary strips) on the
		// plain serial scatter - the chunk machinery costs about as
		// much as the work itself at that scale, and the code
		// degenerates to the serial scatter exactly at one chunk. The
		// threshold sits in the empty gap of the measured batch sizes:
		// the strips stay below ~155K candidates (the largest observed
		// region boundary strip), the main waves start at ~800K, and
		// 2^18 splits the gap with a wide margin on both sides. The
		// fallback is safe at any value (the single chunk path is the
		// serial scatter, the outcome is identical), the chunk count is
		// capped for the load balance of the tiny batches, and the
		// matrix budget caps the pathological meshes with millions of
		// tiny closures at a few tens of MB
		constexpr size_t singleChunkThreshold = 262144;
		constexpr size_t histogramBudgetEntries = size_t(1) << 24;
		constexpr size_t maxScatterChunks = 64;

		const size_t scatterChunkCount = (candidateCount < singleChunkThreshold) ? 1 :
			std::min<size_t>(maxScatterChunks, std::max<size_t>(1,
				histogramBudgetEntries / (closureCount + 1)));
		const size_t scatterChunkSize =
			(candidateCount + scatterChunkCount - 1) / scatterChunkCount;

		// The per chunk histograms, [chunk][closure]
		ScalableVector<u_int> chunkCounts(scatterChunkCount * closureCount, 0);
		tbb::parallel_for(size_t(0), scatterChunkCount, [&](size_t k) {
			const size_t iBegin = k * scatterChunkSize;
			const size_t iEnd = std::min(iBegin + scatterChunkSize, candidateCount);

			u_int * const counts = chunkCounts.data() + k * closureCount;
			for (size_t i = iBegin; i < iEnd; ++i)
				++counts[closureOfCandidate[i]];
		});

		// The per closure totals
		tbb::parallel_for(tbb::blocked_range<size_t>(0, closureCount, 4096),
			[&](const tbb::blocked_range<size_t> &w) {
				for (size_t c = w.begin(); c < w.end(); ++c) {
					size_t total = 0;
					for (size_t k = 0; k < scatterChunkCount; ++k)
						total += chunkCounts[k * closureCount + c];
					closureStart[c + 1] = static_cast<u_int>(total);
				}
			});
		for (size_t c = 0; c < closureCount; ++c)
			closureStart[c + 1] += closureStart[c];

		// The cross chunk prefix, in place: the histogram rows become
		// the per chunk scatter cursors
		tbb::parallel_for(tbb::blocked_range<size_t>(0, closureCount, 4096),
			[&](const tbb::blocked_range<size_t> &w) {
				ScalableVector<u_int> running(w.size());
				for (size_t c = w.begin(); c < w.end(); ++c)
					running[c - w.begin()] = closureStart[c];

				for (size_t k = 0; k < scatterChunkCount; ++k) {
					u_int * const row = chunkCounts.data() + k * closureCount;
					for (size_t c = w.begin(); c < w.end(); ++c) {
						const u_int count = row[c];
						row[c] = running[c - w.begin()];
						running[c - w.begin()] += count;
					}
				}
			});

		// The scatter itself
		ScalableVector<u_int> flatClosures(candidateCount);
		tbb::parallel_for(size_t(0), scatterChunkCount, [&](size_t k) {
			const size_t iBegin = k * scatterChunkSize;
			const size_t iEnd = std::min(iBegin + scatterChunkSize, candidateCount);

			u_int * const cursor = chunkCounts.data() + k * closureCount;
			for (size_t i = iBegin; i < iEnd; ++i)
				flatClosures[cursor[closureOfCandidate[i]]++] = static_cast<u_int>(i);
		});

		// Slice the flat array into the closures (the slot ranges are
		// disjoint)
		ScalableVector<ScalableVector<u_int>> closures(classes.size());
		tbb::parallel_for(size_t(0), classes.size(), [&](size_t c) {
			closures[c].assign(flatClosures.begin() + closureStart[c],
				flatClosures.begin() + closureStart[c + 1]);
		});

		return closures;
	}

	// Class for processing closures in parallel using TBB parallel_reduce.
	//
	// The closures have disjoint triangle sets, so the triangle updates
	// performed by CollapseEdge (including the global deleted/dirty flags)
	// are race-free and need no merge. The closures can still share vertices,
	// but only read only (a collapse writes only the vertex record of its
	// first endpoint, whose triangles all belong to the collapsing closure;
	// the screen space caches are precomputed, so the lazy cache writes never
	// happen across closures). Each body only appends thread-local references
	// (CollapseContext, dropped at the end: the reference list is rebuilt at
	// each iteration) and counts its deleted triangles.
	class ParallelClosureProcessor {
		Simplify& simplify;
		const ScalableVector<ScalableVector<u_int>>& closures;
		const ScalableVector<SimplifyRef>& allCandidates;

		// Local state: appended refs tail and deleted triangles counter
		CollapseContext ctx;

		// The appended star blocks collected from the split bodies
		// (moved in, never copied: the join only chains)
		ScalableVector<RefAppendBlock> appendBlocks;

		// Candidate triangles deleted by this body (for the disjointness check).
		// Cache aligned: one per thread, appended in the parallel processing
		CacheAlignedVector<u_int> deletedCandidates;

	public:
		// Constructor for the master thread. The context counter
		// starts at zero: every call counts only its own deletions and
		// the iteration accumulates the waves through applyResult
		// (pre-loading the global counter here would count the main
		// wave twice, once per wave)
		ParallelClosureProcessor(Simplify& s,
				const ScalableVector<ScalableVector<u_int>>& c,
				const ScalableVector<SimplifyRef>& a)
			: simplify(s), closures(c), allCandidates(a) { }

		// Split constructor for TBB
		ParallelClosureProcessor(ParallelClosureProcessor& other, tbb::split)
			: simplify(other.simplify), closures(other.closures), allCandidates(other.allCandidates) {}

		// Process a range of closures
		void operator()(const tbb::blocked_range<size_t>& r) {
			for (size_t i = r.begin(); i < r.end(); ++i) {
				ProcessClosure(closures[i]);
			}
		}

		// Join (reduce step): merge the sibling's counter and disjointness data
		void join(ParallelClosureProcessor& other) {
			ctx.deletedCount += other.ctx.deletedCount;
			deletedCandidates.insert(deletedCandidates.end(),
					other.deletedCandidates.begin(), other.deletedCandidates.end());

			// Chain the sibling's appended star block (moved, no copy):
			// its own tail and records first, then the blocks it chained
			// from its own splits. The reduce folds every split into the
			// left body, so anything not carried here is destroyed with
			// the sibling (the reduce tree splits several levels deep,
			// which would lose almost every appended reference)
			appendBlocks.emplace_back(std::move(other.ctx.refsTail),
					std::move(other.ctx.refAppends),
					std::move(other.ctx.movedVertices),
					std::move(other.ctx.touchedTriangles));
			appendBlocks.insert(appendBlocks.end(),
					std::make_move_iterator(other.appendBlocks.begin()),
					std::make_move_iterator(other.appendBlocks.end()));
		}

		// Check the closure disjointness and merge the deleted triangles
		// counter. The global triangle flags are already up to date: they are
		// written by the collapses themselves.
		void applyResult() {
			// Assertion: a candidate triangle cannot be deleted in two
			// different closure processes. Debug only: the check sorts
			// every deleted triangle, which would dominate the Release
			// processing phase (and the disjointness is guaranteed by the
			// closure computation, now also region confined)
#ifndef NDEBUG
			std::sort(deletedCandidates.begin(), deletedCandidates.end());
			for (size_t i = 1; i < deletedCandidates.size(); ++i) {
				if (deletedCandidates[i] == deletedCandidates[i - 1]) {
					SDL_LOG("ERROR: Triangle " << deletedCandidates[i] << " was deleted in multiple closures!");
					SDL_LOG("  This indicates a bug in closure computation - triangle sets overlap.");
					assert(false && "Triangle deleted in multiple closures - triangle sets overlap!");
				}
			}
#endif

			// Accumulated and not assigned: the second wave of the
			// iteration (the deferred strip) calls this again on top of
			// the main result (the counter is reset at the beginning
			// of every iteration)
			simplify.deletedTriangles += ctx.deletedCount;

			// Hand the appended star blocks over: the own tail and
			// records first (the own body), then the chained ones (the
			// splits). Serialized: applyResult runs on the master
			// processor only
			simplify.iterationRefAppends.emplace_back(std::move(ctx.refsTail),
					std::move(ctx.refAppends),
					std::move(ctx.movedVertices),
					std::move(ctx.touchedTriangles));
			for (auto& block : appendBlocks)
				simplify.iterationRefAppends.push_back(std::move(block));
			appendBlocks.clear();
		}

	private:
		// Process a single closure
		void ProcessClosure(const ScalableVector<u_int>& closureIndices) {
			// Scalable allocator: recreated for every closure (no caching
			// expected), resized for every candidate
			ScalableVector<unsigned char> deleted0, deleted1;

			// Process each candidate in the closure in order
			for (size_t idx : closureIndices) {
				const SimplifyRef& candidate = allCandidates[idx];
				auto tid = candidate.tid;

				// Skip if the triangle was already deleted (e.g. by an
				// earlier collapse in this closure)
				if (simplify.triangleDeleted[tid]) {
					continue;
				}

				// Try to collapse this edge
				const bool success = simplify.CollapseEdge(tid, candidate.tvertex, ctx, deleted0, deleted1);

				if (success) {
					// Record the collapsed candidate for the disjointness check
					deletedCandidates.push_back(tid);
				}
			}
		}
	};

	// Process all closures using TBB parallel_reduce
	// The closures are sorted in place, by ascending size: the reduce
	// descends the left spine of the range itself, so the small closures
	// must sit there (the big ones land in the stolen right halves, where
	// the thief threads split them among each other)
	void ProcessClosuresParallel(ScalableVector<ScalableVector<u_int>>& closures,
			const ScalableVector<SimplifyRef>& allCandidates) {
		if (closures.empty()) {
			return;
		}

		tbb::parallel_sort(closures.begin(), closures.end(),
				[](const ScalableVector<u_int>& a, const ScalableVector<u_int>& b) {
					return a.size() < b.size();
				});

		// Use parallel_reduce to process closures in parallel.
		//
		// The closures have disjoint triangle sets so the updates of triangles
		// performed by CollapseEdge (including the global deleted/dirty flags)
		// are race-free and need no merge. The closures can still share
		// vertices, but only read only (and the screen caches are
		// precomputed, see the vertexScreen* comment).
		ParallelClosureProcessor processor(*this, closures, allCandidates);

		// Grain size 1: the closure sizes span several orders of magnitude, so
		// count based grains would pin the biggest closures to one thread
		const size_t grain_size = 1;

		SDL_LOG("Simplify: Processing " << closures.size() << " closures on "
			<< tbb::this_task_arena::max_concurrency() << " threads (grain size " << grain_size << ")");

		tbb::parallel_reduce(
			tbb::blocked_range<size_t>(0, closures.size(), grain_size),
			processor
		);

		// Check the closure disjointness and merge the deleted triangles counter
		processor.applyResult();
	}

};

} // anonymous namespace

//------------------------------------------------------------------------------
//------------------------------------------------------------------------------
//------------------------------------------------------------------------------

namespace slg {

using namespace luxrays;
using namespace slg;

// Vertex-level (shape-level) application, see simplify.h
ShapeUPtr SimplifyShape2::ApplyToShape(
	ShapeConstRef srcShape,
	CameraConstPtr camera,
	const float target,
	const float edgeScreenSize,
	const bool preserveBorder,
	const std::string &resultName
) {
	SDL_LOG("SimplifyShape2 (shape-level): " << resultName
		<< " with target " << target);

	if (srcShape.GetSubmeshCount() == 0)
		throw std::runtime_error("Simplify shape on an empty shape: " + resultName);
	if ((edgeScreenSize > 0.f) && !camera)
		throw std::runtime_error("The scene.GetCamera() must be defined in order to enable simplify edgescreensize option");

	const double startTime = WallClockTime();

	// Rebuild each submesh as a light view on the source Shape (sharing its
	// canonical buffer, local data + map kept, O(own vertex count)). Note:
	// sm.GetShape() is NOT necessarily the group Shape object (batch submeshes
	// may reference an adopted payload sub-shape), but the vertex map always
	// indexes the resolved group Shape's buffer -- that is the invariant
	// RegisterMeshShape enforces
	const auto &submeshes = srcShape.GetSubmeshes();
	const size_t subCount = submeshes.size();
	std::vector<ExtTriangleMeshUPtr> views(subCount);
	tbb::parallel_for(tbb::blocked_range<size_t>(0, subCount),
		[&](const tbb::blocked_range<size_t> &r) {
			for (size_t i = r.begin(); i < r.end(); ++i)
				views[i] = MakeGlobalView(submeshes[i].get(), srcShape);
		});

	// Group the submeshes by point-buffer storage, in order of first
	// appearance (deterministic group numbering): each group has its own
	// canonical buffer and its own cardinality/frozen computation
	std::unordered_map<const void *, size_t> groupIndex;
	std::vector<std::vector<size_t>> groupIndices;
	for (size_t i = 0; i < subCount; ++i) {
		const void *bufPtr = views[i]->GetVertexBuffer().Data();
		auto it = groupIndex.find(bufPtr);
		if (it == groupIndex.end()) {
			groupIndex.emplace(bufPtr, groupIndices.size());
			groupIndices.push_back({ i });
		} else {
			groupIndices[it->second].push_back(i);
		}
	}

	struct GroupProc {
		VertexBuffer newBuf;              // compacted canonical buffer (card > 0 kept)
		std::vector<u_int> oldToNew;      // old canonical -> new canonical (NULL_INDEX = dropped)
		std::vector<char> frozen;         // per old canonical index: card >= 2
		size_t bufOffset = 0;             // offset of newBuf in the result buffer
	};
	std::vector<GroupProc> procs(groupIndices.size());
	{
		size_t g = 0;
		size_t bufOffset = 0;
		for (const auto &indices : groupIndices) {
			GroupProc &proc = procs[g];
			proc.bufOffset = bufOffset;
			const VertexBuffer &buf = views[indices[0]]->GetVertexBuffer();
			const size_t P = buf.Count();

			// Cardinality of each canonical point: the number of submeshes
			// of the group owning it. Lockless/atomicless: the submeshes are
			// split into T fixed chunks, each chunk scatters into its OWN
			// count array (disjoint writes), then the T arrays are summed
			// with a fixed pairwise tree merge (deterministic)
			const size_t T = std::min<size_t>(8, std::max<size_t>(1, indices.size()));
			std::vector<std::vector<u_int>> chunkCard(T, std::vector<u_int>(P, 0));
			tbb::parallel_for(tbb::blocked_range<size_t>(0, T),
				[&](const tbb::blocked_range<size_t> &r) {
					for (size_t t = r.begin(); t < r.end(); ++t) {
						const size_t s0 = indices.size() * t / T;
						const size_t s1 = indices.size() * (t + 1) / T;
						auto &cc = chunkCard[t];
						for (size_t s = s0; s < s1; ++s) {
							// The ORIGINAL submesh's map: local -> canonical
							const auto &map = submeshes[indices[s]].get().GetVertexMap();
							for (size_t l = 0; l < map.size(); ++l)
								++cc[map[l]];
						}
					}
				});
			std::vector<u_int> card;
			{   // fixed binary tree merge of the T chunk arrays (deterministic:
				// pair (2i, 2i+1) merged into slot i at each level, odd leftover
				// carried to the next level)
				std::vector<std::vector<u_int>> level = std::move(chunkCard);
				while (level.size() > 1) {
					const size_t n = level.size();
					const size_t half = n / 2;
					// pair (i, i + half) merged into slot i
					tbb::parallel_for(tbb::blocked_range<size_t>(0, half),
						[&](const tbb::blocked_range<size_t> &r) {
							for (size_t i = r.begin(); i < r.end(); ++i) {
								auto &dst = level[i];
								const auto &src = level[i + half];
								for (size_t p = 0; p < P; ++p)
									dst[p] += src[p];
							}
						});
					if (n % 2)
						level[half] = std::move(level[n - 1]);
					level.resize(half + (n % 2));
				}
				card = std::move(level[0]);
			}

			// Compaction of the canonical buffer: points with cardinality 0
			// (owned by no submesh) are dropped; the rest keep a new index.
			// The frozen mask marks the points shared by >= 2 submeshes
			proc.oldToNew.assign(P, NULL_INDEX);
			proc.frozen.assign(P, 0);
			size_t newCount = 0;
			for (size_t p = 0; p < P; ++p) {
				const u_int c = card[p];
				if (c == 0)
					continue;  // sanity: unused canonical point
				proc.oldToNew[p] = (u_int)newCount;
				if (c >= 2)
					proc.frozen[p] = 1;
				++newCount;
			}
			proc.newBuf.Allocate(newCount);
			const auto srcVerts = buf.GetObjects();
			for (size_t p = 0; p < P; ++p)
				if (proc.oldToNew[p] != NULL_INDEX)
					proc.newBuf[proc.oldToNew[p]] = srcVerts[p];
			bufOffset += newCount;
			++g;
		}
	}

	// The result Shape owns ONE canonical buffer: the concatenation of the
	// per-group compacted buffers
	size_t totalVerts = 0;
	for (const auto &proc : procs)
		totalVerts += proc.newBuf.Count();
	VertexBuffer resultBuf(totalVerts);
	for (const auto &proc : procs) {
		const auto v = proc.newBuf.GetObjects();
		for (size_t i = 0; i < v.size(); ++i)
			resultBuf[proc.bufOffset + i] = v[i];
	}
	auto result = std::make_unique<Shape>(resultName, std::move(resultBuf));

	// Shape-level simplify: ONE global error threshold E shared by all the
	// submeshes, so the granularity of the result is error-homogeneous over
	// the whole shape. The target is a GLOBAL triangle budget: it
	// calibrates E once per generation through a rank cut of the merged
	// candidate error pool of all the submeshes (phase 1 below); every
	// submesh then drains at that same E (phase 2). The engines run on the
	// light views (local vertex indices); the frozen mask is canonical, so
	// it is translated to view-local through the view's vertex map, and the
	// export's survivors (view-local) are translated back to old canonical.
	const bool single = subCount == 1;

	// REAL shape borders per group: an edge (canonical vertex pair) used by
	// one triangle only across ALL the submeshes of the group is a real
	// border (a hole in the shape). Island seams are used once per submesh
	// but twice in the shape, so they are NOT real borders (their points
	// are frozen). Computed from the global views, whose triangles index
	// the canonical buffer directly
	std::vector<std::vector<char>> groupRealBorder(groupIndices.size());
	for (size_t g = 0; g < groupIndices.size(); ++g) {
		const auto &indices = groupIndices[g];
		const size_t P = views[indices[0]]->GetVertexBuffer().Count();
		std::unordered_map<std::uint64_t, u_int> edgeCount;
		for (size_t s : indices) {
			const auto tris = views[s]->GetTrianglesAsInts();
			for (size_t t = 0; t + 2 < tris.size(); t += 3) {
				for (u_int c = 0; c < 3; ++c) {
					u_int a = tris[t + c];
					u_int b = tris[t + (c + 1) % 3];
					if (a > b)
						std::swap(a, b);
					++edgeCount[(std::uint64_t(a) << 32) | b];
				}
			}
		}
		std::vector<char> rb(P, 0);
		for (const auto &[key, cnt] : edgeCount) {
			if (cnt == 1) {
				rb[(u_int)(key >> 32)] = 1;
				rb[(u_int)(key & 0xffffffffu)] = 1;
			}
		}
		groupRealBorder[g] = std::move(rb);
	}

	// Per-submesh engines, initialized on their view (quadrics, corner
	// errors, border flags); frozen mask in view-local indices
	size_t totalTris = 0;
	for (size_t i = 0; i < subCount; ++i)
		totalTris += views[i]->GetTotalTriangleCount();
	std::vector<std::unique_ptr<Simplify>> engines(subCount);
	tbb::parallel_for(tbb::blocked_range<size_t>(0, subCount),
		[&](const tbb::blocked_range<size_t> &r) {
			for (size_t i = r.begin(); i < r.end(); ++i) {
				ExtTriangleMesh &view = *views[i];
				const size_t g = groupIndex.at(view.GetVertexBuffer().Data());
				const GroupProc &proc = procs[g];
				const auto &viewMap = view.GetVertexMap();  // view-local -> old canonical

				// Frozen mask in view-local indices
				std::vector<char> frozenLocal(viewMap.size());
				for (size_t l = 0; l < viewMap.size(); ++l)
					frozenLocal[l] = proc.frozen[viewMap[l]];

				auto engine = std::make_unique<Simplify>(view);
				engine->SetFrozenVertices(frozenLocal);
				engine->InitRun(camera, edgeScreenSize, preserveBorder);
				// Real shape borders, not the per-view island borders:
				// preserveBorder protects the holes of the shape only, the
				// island seams are interior (their points are frozen)
				const std::vector<char> &rb = groupRealBorder[g];
				std::vector<char> borderLocal(viewMap.size());
				for (size_t l = 0; l < viewMap.size(); ++l)
					borderLocal[l] = rb[viewMap[l]];
				engine->OverrideBorderMask(borderLocal);
				engines[i] = std::move(engine);
			}
		});

	// Generations over the MERGED candidate error pool of all the submeshes:
	// each generation takes one global rank cut (whose error rank defines
	// E) over the merged pool, then every submesh drains at that same E.
	// The loop stops when the global live count reaches the target budget,
	// when the pool is empty, or when a generation collapses nothing (the
	// mesh topology can not go lower). Bounded at 16 generations
	const float globalTarget = target * (float)totalTris;
	// The rank cut of the first generation in relation with the target:
	// same guess as the single mesh mode - the target fraction divided by
	// the amplification measured on the stress scenes (0.55: a cut of R
	// ended the drain at about 0.55R of the mesh), capped at 1
	constexpr float cascadeAmplification = 0.55f;
	float generationCandidatePercent = std::min(1.f,
			(globalTarget / float(totalTris)) / cascadeAmplification);
	for (int generation = 0; generation < 16; ++generation) {
		// Phase 1: survey the current candidate pool of every submesh
		// (parallel) and merge the error words into one global pool
		std::vector<std::vector<std::uint32_t>> pools(subCount);
		tbb::parallel_for(tbb::blocked_range<size_t>(0, subCount),
			[&](const tbb::blocked_range<size_t> &r) {
				for (size_t i = r.begin(); i < r.end(); ++i)
					pools[i] = engines[i]->SurveyErrorKeys();
			});
		size_t poolTotal = 0;
		for (const auto &p : pools)
			poolTotal += p.size();
		if (poolTotal == 0)
			break;  // no collapse candidate left anywhere
		std::vector<std::uint32_t> globalKeys(poolTotal);
		{
			size_t offset = 0;
			for (size_t i = 0; i < subCount; ++i) {
				std::copy(pools[i].begin(), pools[i].end(), globalKeys.begin() + offset);
				offset += pools[i].size();
			}
		}
		tbb::parallel_sort(globalKeys.begin(), globalKeys.end());

		// The global rank cut: the error at the cut rank is E, the SAME
		// threshold for every submesh of the shape
		const size_t rank = std::max<size_t>(1,
				Floor2UInt(poolTotal * generationCandidatePercent));
		const float E = Simplify::ErrorKeyToFloat(globalKeys[std::min(rank, poolTotal) - 1]);
		SDL_LOG("Simplify: global generation " << generation << " - rank cut "
			<< (boost::format("%.3g") % (generationCandidatePercent * 100.f))
			<< "% of " << poolTotal << " candidates over " << subCount
			<< " submeshes -> global error threshold E = "
			<< (boost::format("%.6g") % E));

		// Phase 2: drain every submesh at the same E (parallel; the
		// submeshes are independent, the frozen points never move)
		std::vector<size_t> genDeleted(subCount);
		tbb::parallel_for(tbb::blocked_range<size_t>(0, subCount),
			[&](const tbb::blocked_range<size_t> &r) {
				for (size_t i = r.begin(); i < r.end(); ++i)
					genDeleted[i] = engines[i]->DrainAtError(E);
			});
		size_t totalDeleted = 0;
		size_t live = 0;
		for (size_t i = 0; i < subCount; ++i) {
			totalDeleted += genDeleted[i];
			live += engines[i]->GetLiveTriangleCount();
		}
		SDL_LOG("Simplify: global generation " << generation << " deleted "
			<< totalDeleted << " triangles, " << live << " of " << totalTris
			<< " left (target " << globalTarget << ")");
		if (live <= globalTarget)
			break;
		if (totalDeleted == 0)
			break;  // nothing collapses below E anymore anywhere

		// Recalibrate the next cut from the cascade this generation
		// measured (its deletions per candidate of the cut), like the
		// single mesh mode; double it when nothing cascaded (a bounded
		// search for the collapsible band)
		const float cascade = float(totalDeleted) / float(rank);
		if (cascade > 0.f) {
			const float needed = (float(live) - globalTarget) / cascade;
			generationCandidatePercent = std::min(1.f, needed / float(poolTotal));
		} else {
			generationCandidatePercent = std::min(1.f, generationCandidatePercent * 2.f);
		}
	}

	// Export each submesh's result and rebase it on the result Shape
	std::vector<ExtTriangleMeshUPtr> resultMeshes(subCount);
	tbb::parallel_for(tbb::blocked_range<size_t>(0, subCount),
		[&](const tbb::blocked_range<size_t> &r) {
			for (size_t i = r.begin(); i < r.end(); ++i) {
				ExtTriangleMesh &view = *views[i];
				const GroupProc &proc = procs[groupIndex.at(view.GetVertexBuffer().Data())];
				const auto &viewMap = view.GetVertexMap();  // view-local -> old canonical

				std::vector<u_int> survivors;  // export-local -> view-local
				ShapeUPtr subShape = engines[i]->ExportExtMesh(&survivors);
				auto &subMesh = subShape->GetSubmeshes()[0].get();

				// Compose: export-local -> view-local -> old canonical -> new
				// canonical (+ group offset)
				const size_t n = subMesh.GetTotalVertexCount();
				std::vector<u_int> map(n);
				for (size_t l = 0; l < n; ++l) {
					const u_int oldCanonical = viewMap[survivors[l]];
					map[l] = (u_int)proc.bufOffset + proc.oldToNew[oldCanonical];
				}
				auto mesh = MakeCompactView(subMesh, *result, map);
				mesh->SetName(single ? resultName : resultName + "i" + ToString(i));
				mesh->SetShapeName(resultName);
				resultMeshes[i] = std::move(mesh);
			}
		});

	// Register the result submeshes serially, in source submesh order
	for (auto &m : resultMeshes)
		result->AddSubmesh(std::move(m));

	SDL_LOG("SimplifyShape2 (shape-level): " << resultName << " done in "
		<< (boost::format("%.3f") % (WallClockTime() - startTime)) << "secs");
	return result;
}

} // namespace slg

//------------------------------------------------------------------------------
//
// The MIT License notice of the original code this file derives from:
//
// Copyright (c) 2014 Sven Forstmann
//
// Permission is hereby granted, free of charge, to any person obtaining
// a copy of this software and associated documentation files (the
// "Software"), to deal in the Software without restriction, including
// without limitation the rights to use, copy, modify, merge, publish,
// distribute, sublicense, and/or sell copies of the Software, and to
// permit persons to whom the Software is furnished to do so, subject to
// the following conditions:
//
// The above copyright notice and this permission notice shall be
// included in all copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
// EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
// MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
// IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY
// CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
// TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
// SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.

// vim: autoindent noexpandtab tabstop=4 shiftwidth=4

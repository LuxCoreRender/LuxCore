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

#ifndef _SLG_SUBDIVSHAPE_H
#define	_SLG_SUBDIVSHAPE_H

#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "slg/usings.h"
#include "slg/shape_modifiers/shape.h"
#include "slg/shape_modifiers/subdiv_corner_data.h"
#include "slg/shape_modifiers/subdiv_envelope.h"

namespace slg {

// How the creases (sharp edges) of a subdiv shape are determined
enum class SubdivCreaseMode {
	NONE,       // no creases at all
	COMPUTED,   // computed from the dihedral angles (sharpnessthreshold) with a uniform creaseweight
	IMPORTED    // read from the mesh crease data (PLY edge element / DefineMeshExt crease_pairs);
	            // falls back to NONE when the mesh carries no crease data
};

class SubdivShape {
public:
	static float MaxEdgeScreenSize(CameraConstRef camera, luxrays::ExtTriangleMeshRef srcMesh);
	// Shape-level application (the single subdiv entry point): subdivide the
	// merged envelope of the source shape's submeshes ONCE per point-buffer
	// group, then resplit per source submesh (by base-face range; or per
	// material slot when matSlot >= 0). Result submeshes are named resultName
	// ("i"+index appended when the source shape has several submeshes).
	//
	// Uniform path (maxEdgeScreenSize <= 0): a single ApplySubdiv at maxLevel;
	// the subdivided envelope is cached (keyed by point buffer + subdiv
	// params) and shared by all subdiv shapes of the same source shape.
	// Adaptive path (maxEdgeScreenSize > 0, requires camera): the subdivision
	// level is recomputed from the camera projection at each step until the
	// max-edge-screen-size target is reached (never cached: the level depends
	// on the camera).
	static luxrays::ShapeUPtr ApplyToShape(
		luxrays::ShapeConstRef srcShape,
		const u_int maxLevel,
		const float sharpnessThresholdRadians,
		const float creaseWeight,
		const SubdivCreaseMode creaseMode,
		const int matSlot,
		const std::string &resultName,
		CameraConstPtr camera = CameraConstPtr(),
		const float maxEdgeScreenSize = 0.f
	);

	static luxrays::ShapeUPtr ApplySubdiv(
		luxrays::ExtTriangleMeshRef srcMesh,
		const u_int maxLevel,
		const float sharpnessThresholdRadians,
		const float creaseWeight,
		const SubdivCreaseMode creaseMode = SubdivCreaseMode::COMPUTED,
		std::vector<u_int> *triBaseFace = nullptr,
		const SubdivCornerData *cornerData = nullptr,
		SubdivCornerData *outCorner = nullptr
	);

	// Access to the shared subdivided-envelope cache (see SubdivEnvelopeCache).
	// The cache is owned by a process-global static so the subdiv run of a
	// source Shape's envelope survives across the several per-material-slot
	// (matslot) SubdivShape instances of that Shape.
	static std::shared_ptr<SubdivEnvelopeCache> GetEnvelopeCache();
	static std::mutex &EnvelopeCacheMutex();
	static std::unordered_map<std::string, SubdivEnvelopeCache::Entry> &EnvelopeCache();

private:
	// Adaptive subdivision loop (maxEdgeScreenSize > 0): subdivide the
	// envelope step by step, recomputing the level from the camera projection
	// until the target max edge screen size is reached or maxLevel steps are
	// done. triBaseFace is chained through the steps (triBaseFace[t] = base
	// envelope face of output triangle t), so the result can be resplit per
	// source submesh exactly like the uniform path.
	static luxrays::ShapeUPtr ApplyAdaptiveSubdiv(
		CameraConstRef camera,
		luxrays::ExtTriangleMeshRef envelope,
		const u_int maxLevel,
		const float maxEdgeScreenSize,
		const float sharpnessThresholdRadians,
		const float creaseWeight,
		const SubdivCreaseMode creaseMode,
		std::vector<u_int> *triBaseFace,
		const SubdivCornerData *cornerData,
		SubdivCornerData *outCorner
	);

};

}

#endif	/* _SLG_SUBDIVSHAPE_H */
// vim: autoindent noexpandtab tabstop=4 shiftwidth=4

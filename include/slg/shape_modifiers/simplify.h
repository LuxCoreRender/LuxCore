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

#ifndef _SLG_SIMPLIFYSHAPE2_H
#define	_SLG_SIMPLIFYSHAPE2_H


#include "luxrays/usings.h"
#include "slg/usings.h"

namespace slg {

// Simplify is a shape-level (vertex-level) modifier only: it is applied
// through the static ApplyToShape() below (parseshapes routes "simplify"
// there; the legacy mesh-level path is SimplifyShape in simplify_old.h).
class SimplifyShape2 {
public:
	// Vertex-level (shape-level) application: each submesh of the source
	// Shape is simplified separately (in parallel), but with ONE GLOBAL
	// error threshold E shared by all the submeshes: each generation takes
	// a single rank cut over the merged candidate error pool of all the
	// submeshes, and every submesh drains at that same E, so the
	// granularity of the result is error-homogeneous over the whole shape.
	// The target is a global triangle budget (used to calibrate E), not a
	// per-submesh count. The points shared by several submeshes
	// (cardinality >= 2 over the shape's canonical buffer) are preserved
	// -- they are never removed and never move: an edge removing one is
	// rejected, and an edge collapsing into one has its collapse point
	// forced to its exact position, so the per-submesh engines stay
	// independent and a shared E is well defined. preserveBorder protects
	// the real shape borders only (edges used once across all the
	// submeshes), not the per-submesh island seams, which are interior.
	// Points owned by no submesh (cardinality 0) are dropped
	// from the result buffer. Returns the result Shape (one buffer, one
	// result submesh per source submesh, in order).
	static luxrays::ShapeUPtr ApplyToShape(
		luxrays::ShapeConstRef srcShape,
		CameraConstPtr camera,
		const float target,
		const float edgeScreenSize,
		const bool preserveBorder,
		const std::string &resultName
	);
};

} // namespace slg


#endif	/* _SLG_SIMPLIFYSHAPE2_H */
// vim: autoindent noexpandtab tabstop=4 shiftwidth=4

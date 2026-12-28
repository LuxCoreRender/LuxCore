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

#ifndef _SLG_MESHSHAPE_H
#define	_SLG_MESHSHAPE_H

#include <string>

#include "slg/shape_modifiers/shape.h"

namespace slg {

class MeshShape : public ShapeModifier {
public:
	// Takes ownership of the Shape owning the mesh
	MeshShape(luxrays::ShapeUPtr&& shape);
	MeshShape(const std::string &fileName);
	virtual ~MeshShape();

	virtual ShapeType GetType() const override { return MESH; }

	void SetLegacyNegativeScale(const bool v);
	void SetLocal2World(const luxrays::Transform &trans);
	void ApplyTransform(const luxrays::Transform &trans);

protected:
	virtual luxrays::ExtTriangleMeshUPtr RefineImpl(SceneConstRef scene) override;
};

}

#endif	/* _SLG_MESHSHAPE_H */
// vim: autoindent noexpandtab tabstop=4 shiftwidth=4

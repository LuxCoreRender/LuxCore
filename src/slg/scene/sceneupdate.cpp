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

#include "luxrays/core/dataset.h"
#include "luxrays/core/intersectiondevice.h"
#include "slg/scene/scene.h"
#include "luxrays/core/shape.h"

using namespace std;
using namespace luxrays;
using namespace slg;

void Scene::UpdateObjectTransformation(const string &objName, const Transform &trans) {
	if (!objDefs.IsSceneObjectDefined(objName))
		throw runtime_error("Unknown object in Scene::UpdateObjectTransformation(): " + objName);

	auto& obj = objDefs.GetSceneObject(objName);
	auto& mesh = obj.GetExtMesh();
	// The Shape transformed with the object (plain triangle meshes only)
	const Shape *transformedShape = nullptr;

	try {
		auto& instanceMesh = dynamic_cast<ExtInstanceTriangleMesh&>(mesh);
		instanceMesh.SetTransformation(trans);
		editActions.AddAction(GEOMETRY_TRANS_EDIT);
	} catch(std::bad_cast&) {
		// Plain triangle mesh: transform through its Shape (the Shape owns
		// the vertex buffer and propagates to the submeshes' normals)
		const string shapeName = mesh.GetShapeName().empty() ? mesh.GetName() : mesh.GetShapeName();
		auto& shape = shapeDefs.GetShape(shapeName);
		shape.ApplyTransform(trans);
		transformedShape = &shape;
		editActions.AddAction(GEOMETRY_EDIT);
	}

	auto updateLights = [&](const SceneObject &o) {
		if (!o.GetMaterial().IsLightSource())
			return;

		// Have to update all light sources using this mesh
		const string prefix = Scene::EncodeTriangleLightNamePrefix(o.GetName());
		for (u_int i = 0; i < o.GetExtMesh().GetTotalTriangleCount(); ++i)
			lightDefs.GetLightSource(prefix + ToString(i)).Preprocess();

		editActions.AddActions(LIGHTS_EDIT | LIGHT_TYPES_EDIT);
	};

	updateLights(obj);

	// The other submeshes of the Shape have been transformed too
	if (transformedShape && (transformedShape->GetSubmeshCount() > 1)) {
		for (u_int i = 0; i < objDefs.GetSize(); ++i) {
			auto& o = objDefs.GetSceneObject(i);
			auto *m = dynamic_cast<const ExtTriangleMesh *>(&o.GetExtMesh());
			if (m && (&o != &obj) && transformedShape->HasSubmesh(*m))
				updateLights(o);
		}
	}
}

void Scene::UpdateObjectMaterial(const string &objName, const string &matName) {

	if (!objDefs.IsSceneObjectDefined(objName))
		throw runtime_error("Unknown object in Scene::UpdateObjectMaterial(): " + objName);
	if (!matDefs.IsMaterialDefined(matName))
		throw runtime_error("Unknown material in Scene::UpdateObjectMaterial(): " + matName);

	auto& obj = objDefs.GetSceneObject(objName);

	// Check if the object is a light source
	if (obj.GetMaterial().IsLightSource()) {
		// Delete all old triangle lights
		lightDefs.DeleteLightSourceStartWith(Scene::EncodeTriangleLightNamePrefix(obj.GetName()));

		editActions.AddActions(LIGHTS_EDIT | LIGHT_TYPES_EDIT);
	}
	
	// Get the material
	auto& mat = matDefs.GetMaterial(matName);
	obj.SetMaterial(mat);
	
	// Check if the object is now a light source
	if (mat.IsLightSource()) {
		SDL_LOG("The " << objName << " object is a light sources with " << obj.GetExtMesh().GetTotalTriangleCount() << " triangles");

		objDefs.DefineIntersectableLights(lightDefs, obj);

		editActions.AddActions(LIGHTS_EDIT | LIGHT_TYPES_EDIT);
	}

	editActions.AddActions(MATERIALS_EDIT | MATERIAL_TYPES_EDIT);
}
// vim: autoindent noexpandtab tabstop=4 shiftwidth=4

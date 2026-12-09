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

#ifndef _SLG_SCENEOBJECTDEFS_H
#define	_SLG_SCENEOBJECTDEFS_H

#include <string>
#include <vector>

#include "luxrays/core/namedobjectvector.h"
#include "slg/scene/sceneobject.h"
#include "slg/usings.h"

namespace slg {

//------------------------------------------------------------------------------
// SceneObjectDefinitions
//------------------------------------------------------------------------------

class SceneObjectDefinitions {
public:
	SceneObjectDefinitions() { }
	~SceneObjectDefinitions() { }

	bool IsSceneObjectDefined(const std::string &name) const {
		return objs.IsObjDefined(name);
	}
	std::tuple<SceneObject&, SceneObjectUPtr> DefineSceneObject(SceneObjectUPtr&& m);

	// Batch-insert variant for bulk duplication: objName must be new (caller
	// guarantees it and has Reserve()d), it is moved, no duplicate check.
	// Returns the index of the inserted object. (The mesh->objects mapping is
	// no longer maintained at insert time; UpdateMeshReferences rebuilds it
	// on demand — redefinitions are rare.)
	u_int DefineSceneObjectNew(const std::string &objName, SceneObjectUPtr &&m) {
		return objs.DefineObjNew(objName, std::move(m));
	}
	// Same, with a precomputed name hash (computed in parallel by the caller)
	u_int DefineSceneObjectNewHashed(const uint64_t h, const std::string &objName, SceneObjectUPtr &&m) {
		return objs.DefineObjNewHashed(h, objName, std::move(m));
	}
	void DefineIntersectableLights(LightSourceDefinitions &lightDefs, MaterialConstRef newMat) const;
	void DefineIntersectableLights(LightSourceDefinitions &lightDefs, SceneObjectConstRef obj) const;

	SceneObjectConstRef GetSceneObject(const std::string &name) const {
		return dynamic_cast<SceneObjectConstRef>(objs.GetObj(name));
	}
	SceneObjectRef GetSceneObject(const std::string &name) {
		return dynamic_cast<SceneObjectRef>(objs.GetObj(name));
	}
	SceneObjectConstRef GetSceneObject(const u_int index) const {
		return dynamic_cast<SceneObjectConstRef>(objs.GetObj(index));
	}
	SceneObjectRef GetSceneObject(const u_int index) {
		return dynamic_cast<SceneObjectRef>(objs.GetObj(index));
	}
	u_int GetSceneObjectIndex(const std::string &name) const {
		return objs.GetIndex(name);
	}
	u_int GetSceneObjectIndex(SceneObjectConstRef so) const {
		return objs.GetIndex(so);
	}

	u_int GetSize() const {
		return objs.GetSize();
	}
	void Reserve(const size_t n) {
		objs.Reserve(n);
	}

	// Sort the index vectors once after a bulk run of DefineSceneObjectNew
	void FinalizeBulk() {
		objs.FinalizeBulk();
	}
	auto GetSceneObjectNames() const {
		return objs.GetNames();
	}

	// Update any reference to oldMat with newMat
	void UpdateMaterialReferences(MaterialConstRef oldMat, MaterialRef newMat);
	// Update any reference to oldMesh with newMesh. It returns also the
	// list of modified objects
	void UpdateMeshReferences(
		luxrays::ExtMeshConstRef oldMesh,
		luxrays::ExtMeshRef newMesh,
		std::unordered_set<const SceneObject *> &modifiedObjsList
	);

	SceneObjectUPtr DeleteSceneObject(const std::string &name) {
		return objs.DeleteObj<SceneObject>(name);
	}

	void DeleteSceneObjects(const std::vector<std::string> &names) {
		objs.DeleteObjs(names);
	}
 
	friend class slg::ExtMeshCache;

private:
	luxrays::NamedObjectVector objs;
};

}

#endif	/* _SLG_SCENEOBJECTDEFS_H */
// vim: autoindent noexpandtab tabstop=4 shiftwidth=4

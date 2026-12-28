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

#include <atomic>
#include <chrono>
#include <string_view>

#include <tbb/blocked_range.h>
#include <tbb/parallel_for.h>
#include <tbb/parallel_reduce.h>

#include "slg/scene/scene.h"
#include "luxrays/core/shape.h"
#include "slg/utils/filenameresolver.h"

using namespace std;
using namespace luxrays;
using namespace slg;

namespace slg {
atomic<u_int> defaultObjectIDIndex(0);
}

// Reusable key buffer for property lookups: building "base + suffix" into a
// pre-reserved std::string avoids one heap allocation per lookup (property
// keys are ~50-70 chars, above SSO). One instance per loop iteration / per
// function call, so the parallel parse phase gives each thread its own.
struct SuffixKey {
	std::string buf;
	void Reserve(const std::string &base, size_t maxSuffix) {
		buf.reserve(base.size() + maxSuffix);
	}
	const std::string &operator()(const std::string &base, const char *suffix) {
		buf.assign(base);
		buf.append(suffix);
		return buf;
	}
};

// std::string_view version of Property::ExtractField (which boost::split-
// allocates a whole vector per call); empty view when the field doesn't exist.
static std::string_view ExtractFieldView(const std::string_view name, const unsigned int index) {
	size_t start = 0;
	for (unsigned int i = 0; i < index; ++i) {
		const size_t dot = name.find('.', start);
		if (dot == std::string_view::npos)
			return {};
		start = dot + 1;
	}
	const size_t dot = name.find('.', start);
	return name.substr(start, dot == std::string_view::npos ? std::string_view::npos : dot - start);
}


void Scene::ParseObjects(const Properties &props) {
	std::vector<string> objKeys = props.GetAllUniqueSubNames("scene.objects");
	if (objKeys.size() == 0) {
		// There are not object definitions
		return;
	}

	// Validate the names and detect the objects that need the fully serial
	// path, in ONE parallel pass (props is not mutated during parse, so the
	// lock-free IsDefinedPtr reads are safe). The first syntax error is
	// reported after the loop, so the message stays deterministic.
	// Objects that mutate shared state inside CreateObject or depend on key
	// order in the define phase (legacy inline meshes call DefineMesh, bake
	// maps call ImageMapCache::DefineImageMap, redefinitions delete the old
	// object's triangle lights) must keep the serial path to preserve those
	// semantics exactly.
	std::atomic<bool> serialPath{false};
	std::atomic<size_t> firstBadKey{(size_t)-1};
	tbb::parallel_for(tbb::blocked_range<size_t>(0, objKeys.size()),
		[&](const tbb::blocked_range<size_t> &r) {
			SuffixKey skey;
			for (size_t i = r.begin(); i < r.end(); ++i) {
				const string &key = objKeys[i];
				const std::string_view objNameV = ExtractFieldView(key, 2);
				if (objNameV.empty()) {
					size_t expected = (size_t)-1;
					firstBadKey.compare_exchange_strong(expected, i);
					continue;
				}
				const string objName(objNameV);
				const string propName = "scene.objects." + objName;
				skey.Reserve(propName, 24);
				if (objDefs.IsSceneObjectDefined(objName) ||
						props.IsDefinedPtr(skey(propName, ".ply")) ||
						props.IsDefinedPtr(skey(propName, ".vertices")) ||
						props.IsDefinedPtr(skey(propName, ".bake.combined.file")) ||
						props.IsDefinedPtr(skey(propName, ".bake.lightmap.file")))
					serialPath = true;
			}
		});
	if (firstBadKey.load() != (size_t)-1)
		throw runtime_error("Syntax error in " + objKeys[firstBadKey.load()]);

	double lastPrint = WallClockTime();
	u_int objCount = 0;
	if (!serialPath) {
		// Parse the definitions in parallel; define them serially in the
		// original key order so object insertion order, harlequin IDs and
		// triangle-light creation order are unchanged. ParseObjectDefinition
		// only reads props/materials/meshes at this point (pending instance/
		// motion meshes are inserted later, in the serial phase).
		const size_t objTotal = objKeys.size();
		std::vector<u_int> objIDs(objTotal);
		for (size_t i = 0; i < objTotal; ++i) {
			// In order to have harlequin colors with OBJECT_ID output
			const u_int index = defaultObjectIDIndex++;
			objIDs[i] = ((u_int)(RadicalInverse(index + 1, 2) * 255.f + .5f)) |
					(((u_int)(RadicalInverse(index + 1, 3) * 255.f + .5f)) << 8) |
					(((u_int)(RadicalInverse(index + 1, 5) * 255.f + .5f)) << 16);
		}
		// Phase A: parse the definitions and build the pending instance/motion
		// meshes in parallel, WITHOUT the mesh-def lock. Nothing writes the
		// mesh cache in this phase (inline .ply/.vertices and bake objects
		// were routed to the serial path by the pre-scan above), so the cache
		// reads in ParseObjectDefinition are race-free.
		std::vector<PendingObject> pendings(objTotal);
		tbb::parallel_for(tbb::blocked_range<size_t>(0, objTotal),
			[&](const tbb::blocked_range<size_t> &r) {
				for (size_t i = r.begin(); i < r.end(); ++i) {
					pendings[i] = ParseObjectDefinition(objIDs[i], Property::ExtractField(objKeys[i], 2), props);
					// Plain-shape objects: resolve the mesh (shared-lock read,
					// race-free) and build the SceneObject here, so the serial
					// phase B only does the cache insert
					if (!pendings[i].pendingMesh) {
						auto &mesh = extMeshCache.GetExtMesh(pendings[i].meshName);
						auto scnObj = std::make_unique<SceneObject>(
							mesh, *pendings[i].mat, pendings[i].objID,
							pendings[i].cameraInvisible, pendings[i].holdout);
						scnObj->SetName(pendings[i].objName);
						pendings[i].scnObj = std::move(scnObj);
					}
				}
			});
		// Phase B: prepare the per-object insert entries in parallel (name
		// extraction + object handoff — pure per-item work), then insert
		// serially in the original key order, so object insertion order,
		// harlequin IDs and triangle-light creation order are unchanged.
		// Plain-shape objects use the batch insert (DefineSceneObjectNew: no
		// duplicate-check lookup — the pre-scan routed redefinitions to the
		// serial path, so all names here are fresh); pending meshes are still
		// defined here (DefineParsedObject -> DefineMesh takes the lock per
		// mesh).
		struct PendingInsert {
			string objName;
			uint64_t objNameHash = 0;
			SceneObjectUPtr scnObj;  // set for plain-shape objects
		};
		// (indexed writes into a pre-sized vector: equivalent to a
		// parallel_reduce with an ordered left join, but without requiring a
		// copyable accumulator — PendingInsert holds a unique_ptr)
		std::vector<PendingInsert> inserts(objTotal);
		tbb::parallel_for(tbb::blocked_range<size_t>(0, objTotal),
			[&](const tbb::blocked_range<size_t> &r) {
				for (size_t i = r.begin(); i < r.end(); ++i) {
					inserts[i].objName = Property::ExtractField(objKeys[i], 2);
					// precompute the name hash in parallel: the serial
					// insert loop must not hash the ~60-char key again
					inserts[i].objNameHash = std::hash<std::string>{}(inserts[i].objName);
					if (pendings[i].scnObj)
						inserts[i].scnObj = std::move(pendings[i].scnObj);
				}
			});
		for (size_t i = 0; i < objTotal; ++i) {
			const string &objName = inserts[i].objName;
			SceneObjectUPtr scnObj;
			u_int objIndex;
			if (inserts[i].scnObj) {
				scnObj = std::move(inserts[i].scnObj);
				objIndex = objDefs.DefineSceneObjectNewHashed(inserts[i].objNameHash, objName, std::move(scnObj));
			} else {
				scnObj = DefineParsedObject(pendings[i], props);
				auto [obj, oldObjPtr] = objDefs.DefineSceneObject(std::move(scnObj));
				objIndex = objDefs.GetSceneObjectIndex(obj.GetName());
			}
			auto &obj = objDefs.GetSceneObject(objIndex);

			// Check if it is a light source
			auto& mat = obj.GetMaterial();
			if (mat.IsLightSource()) {
				SDL_LOG("The " << objName << " object is a light sources with " << obj.GetExtMesh().GetTotalTriangleCount() << " triangles");

				objDefs.DefineIntersectableLights(lightDefs, obj);
			}

			++objCount;

			const double now = WallClockTime();
			if (now - lastPrint > 2.0) {
				SDL_LOG("Scene objects count: " << objCount);
				lastPrint = now;
			}
		}
		// Sort the object index once for the whole batch (the batch inserts
		// above skipped the per-insert duplicate-check lookups)
		objDefs.FinalizeBulk();
	} else {
		for(const string &key: objKeys) {
			// Extract the object name
			const string objName = Property::ExtractField(key, 2);

			if (objDefs.IsSceneObjectDefined(objName)) {
				// A replacement for an existing object
				auto& oldObj = objDefs.GetSceneObject(objName);
				const bool wasLightSource = oldObj.GetMaterial().IsLightSource();

				// Check if the old object was a light source
				if (wasLightSource) {
					editActions.AddActions(LIGHTS_EDIT | LIGHT_TYPES_EDIT);

					// Delete all old triangle lights
					lightDefs.DeleteLightSourceStartWith(Scene::EncodeTriangleLightNamePrefix(oldObj.GetName()));
				}
			}

			// In order to have harlequin colors with OBJECT_ID output
			const u_int index = defaultObjectIDIndex++;
			const u_int objID = ((u_int)(RadicalInverse(index + 1, 2) * 255.f + .5f)) |
					(((u_int)(RadicalInverse(index + 1, 3) * 255.f + .5f)) << 8) |
					(((u_int)(RadicalInverse(index + 1, 5) * 255.f + .5f)) << 16);
			auto objptr = CreateObject(objID, objName, props);
			//SceneObjectRef obj = objDefs.DefineSceneObject(objptr);
			auto [obj, oldObjPtr] = objDefs.DefineSceneObject(std::move(objptr));

			// Check if it is a light source
			auto& mat = obj.GetMaterial();
			if (mat.IsLightSource()) {
				SDL_LOG("The " << objName << " object is a light sources with " << obj.GetExtMesh().GetTotalTriangleCount() << " triangles");

				objDefs.DefineIntersectableLights(lightDefs, obj);
			}

			++objCount;

			const double now = WallClockTime();
			if (now - lastPrint > 2.0) {
				SDL_LOG("Scene objects count: " << objCount);
				lastPrint = now;
			}
		}
	}
	SDL_LOG("Scene objects count: " << objCount);


	editActions.AddActions(GEOMETRY_EDIT);
}

// Lock-free property reads for the parallel object-parse phase:
// Properties::Get()/IsDefined() lock a mutex and clone the Property on every
// call, which would serialize the parallel phase. Safe here because the
// Properties object is not written while objects are being parsed.
static bool PropDefined(const Properties &props, const std::string &name) {
	return props.GetPtr(name) != nullptr;
}

template<class T>
static T PropGet(const Properties &props, const std::string &name, const T &defaultVal) {
	const Property *p = props.GetPtr(name);
	if (p == nullptr || p->GetSize() == 0)
		return defaultVal;
	return p->Get<T>();
}

Scene::PendingObject Scene::ParseObjectDefinition(const u_int defaultObjID, const string &objName, const Properties &props) {
	const string propName = "scene.objects." + objName;
	SuffixKey skey;
	skey.Reserve(propName, 32);

	// Extract the material name
	const string matName = PropGet(props, skey(propName, ".material"), string(""));
	if (matName == "")
		throw runtime_error("Syntax error in object material reference: " + objName);

	// Get the material
	if (!matDefs.IsMaterialDefined(matName))
		throw runtime_error("Unknown material: " + matName);

	PendingObject p;
	p.objName = objName;
	p.mat = &matDefs.GetMaterial(matName);

	// Get the mesh
	string shapeName;
	if (PropDefined(props, skey(propName, ".ply"))) {
		// For compatibility with the past SDL syntax
		shapeName = PropGet(props, skey(propName, ".ply"), string(""));

		if (!extMeshCache.IsExtMeshDefined(shapeName)) {
			// It is a mesh to define
			auto shape = ExtTriangleMesh::Load(SLG_FileNameResolver.ResolveFile(shapeName));
			auto meshes = shape->ReleaseOwnedMeshes();
			auto &mesh = *meshes[0];  // Assumption: only 1 mesh in ply
			mesh.SetName(shapeName);
			mesh.SetShapeName(shapeName);
			shape->SetName(shapeName);

			const Matrix4x4 mat = PropGet(props, skey(propName, ".appliedtransformation"), Matrix4x4::MAT_IDENTITY);
			mesh.SetLocal2World(Transform(mat));

			DefineShape(std::move(shape));
			DefineMesh(std::move(meshes[0]));
		}
	} else if (PropDefined(props, skey(propName, ".vertices"))) {
		// For compatibility with the past SDL syntax
		shapeName = "InlinedMesh-" + objName;

		if (!extMeshCache.IsExtMeshDefined(shapeName)) {
			// It is a mesh to define
			auto shape = CreateInlinedShape(shapeName, propName, props);
			auto meshes = shape->ReleaseOwnedMeshes();
			auto &mesh = *meshes[0];  // Assumption: only 1 mesh in shape
			mesh.SetName(shapeName);
			mesh.SetShapeName(shapeName);
			shape->SetName(shapeName);
			DefineShape(std::move(shape));
			DefineMesh(std::move(meshes[0]));
		}
	} else if (PropDefined(props, skey(propName, ".shape"))) {
		shapeName = PropGet(props, skey(propName, ".shape"), string(""));

		if (!extMeshCache.IsExtMeshDefined(shapeName))
			throw runtime_error("Unknown shape: " + shapeName);
	} else
		throw runtime_error("Missing shape in object definition: " + objName);

	// Check if I have to use a motion mesh, instance mesh or normal mesh
	if (PropDefined(props, skey(propName, ".motion.0.time"))) {
		// Build the motion system
		vector<float> times;
		vector<Transform> transforms;
		for (u_int i = 0;; ++i) {
			const string prefix = propName + ".motion." + ToString(i);
			if (!PropDefined(props, prefix + ".time"))
				break;

			const float t = PropGet(props, prefix + ".time", 0.0);
			if (i > 0 && t <= times.back())
				throw runtime_error(objName + " motion time must be monotonic");
			times.push_back(t);

			const Matrix4x4 mat = PropGet(props, prefix + ".transformation", Matrix4x4::MAT_IDENTITY);
			// NOTE: Transform for MotionSystem are global2local for scene objects
			// and not local2global for camera
			transforms.push_back(Inverse(Transform(mat)));
		}

		MotionSystem ms(times, transforms);
		const string motionShapeName = "MotionMesh-" + objName;
		// Build the motion mesh now, but defer its insertion into the mesh
		// cache to DefineParsedObject() (serial), so this function only reads
		// the cache and can run in parallel
		auto &baseMesh = extMeshCache.GetExtMesh(shapeName);
		try {
			auto &etMesh = dynamic_cast<ExtTriangleMesh &>(baseMesh);
			auto motMesh = std::make_unique<ExtMotionTriangleMesh>(etMesh, ms);
			motMesh->SetName(motionShapeName);
			p.pendingMesh = std::move(motMesh);
		} catch (std::bad_cast &) {
			throw runtime_error("Wrong mesh type in Scene::ParseObjectDefinition(): " + shapeName);
		}
		p.meshName = motionShapeName;
	} else if (PropDefined(props, skey(propName, ".transformation"))) {
		const Matrix4x4 mat = PropGet(props, skey(propName, ".transformation"), Matrix4x4::MAT_IDENTITY);

		const string InstanceShapeName = "InstanceMesh-" + objName;
		auto &baseMesh = extMeshCache.GetExtMesh(shapeName);
		try {
			auto &etMesh = dynamic_cast<ExtTriangleMesh &>(baseMesh);
			auto iMesh = std::make_unique<ExtInstanceTriangleMesh>(etMesh, Transform(mat));
			iMesh->SetName(InstanceShapeName);
			p.pendingMesh = std::move(iMesh);
		} catch (std::bad_cast &) {
			throw runtime_error("Wrong mesh type in Scene::ParseObjectDefinition(): " + shapeName);
		}
		p.meshName = InstanceShapeName;
	} else {
		p.meshName = shapeName;
	}

	p.objID = PropGet(props, skey(propName, ".id"), defaultObjID);
	p.cameraInvisible = PropGet(props, skey(propName, ".camerainvisible"), false);
	p.holdout = PropGet(props, skey(propName, ".holdout"), false);

	return p;
}

SceneObjectUPtr Scene::DefineParsedObject(PendingObject &p, const Properties &props) {
	const string propName = "scene.objects." + p.objName;
	SuffixKey skey;
	skey.Reserve(propName, 32);

	// Insert the pending instance/motion mesh into the cache (serial), else
	// just reference the existing mesh
	ExtMeshRef mesh = p.pendingMesh
		? std::get<0>(DefineMesh(std::move(p.pendingMesh)))
		: extMeshCache.GetExtMesh(p.meshName);

	// Build the scene object
	auto scnObj = std::make_unique<SceneObject>(mesh, *p.mat, p.objID, p.cameraInvisible, p.holdout);
	scnObj->SetName(p.objName);

	if (PropDefined(props, skey(propName, ".bake.combined.file"))) {
		ImageMapUPtr imgMap = ImageMap::FromProperties(props, skey(propName, ".bake.combined"));

		// Add the image map to the cache
		const string name ="LUXCORE_BAKEMAP_COMBINED_" + propName;
		imgMap->SetName(name);
		imgMapCache.DefineImageMap(std::move(imgMap));

		const u_int uvIndex = Clamp(PropGet(props, skey(propName, ".bake.combined.uvindex"), 0u), 0u, EXTMESH_MAX_DATA_COUNT);

		scnObj->SetBakeMap(*imgMap, COMBINED, uvIndex);
	} else if (PropDefined(props, skey(propName, ".bake.lightmap.file"))) {
		auto imgMap = ImageMap::FromProperties(props, skey(propName, ".bake.lightmap"));

		// Add the image map to the cache
		const string name ="LUXCORE_BAKEMAP_LIGHTMAP_" + propName;
		imgMap->SetName(name);
		auto& ref = imgMapCache.DefineImageMap(std::move(imgMap));

		const u_int uvIndex = Clamp(PropGet(props, skey(propName, ".bake.lightmap.uvindex"), 0u), 0u, EXTMESH_MAX_DATA_COUNT);

		scnObj->SetBakeMap(ref, LIGHTMAP, uvIndex);
	}

	return scnObj;
}

SceneObjectUPtr Scene::CreateObject(const u_int defaultObjID, const string &objName, const Properties &props) {
	PendingObject p = ParseObjectDefinition(defaultObjID, objName, props);
	return DefineParsedObject(p, props);
}

void Scene::DuplicateObject(const std::string &srcObjName, const std::string &dstObjName,
		const luxrays::Transform &trans, const u_int dstObjID) {
	auto& srcObj = objDefs.GetSceneObject(srcObjName);

	// Check the type of mesh
	std::string instanceShapeName;
	auto& srcMesh = srcObj.GetExtMesh();
	switch (srcMesh.GetType()) {
		case TYPE_EXT_TRIANGLE: {
			// Create an instance of the mesh
			instanceShapeName = "InstanceMesh-" + dstObjName;
			DefineMesh(instanceShapeName, srcMesh.GetName(), trans);
			break;
		}
		case TYPE_EXT_TRIANGLE_INSTANCE: {
			// Get the instanced mesh
			auto& srcInstanceMesh = static_cast<const ExtInstanceTriangleMesh&>(srcMesh);
			auto& baseMesh = static_cast<const ExtTriangleMesh&>(
				srcInstanceMesh.GetTriangleMesh()
			);

			// Create the new instance of the base mesh
			instanceShapeName = "InstanceMesh-" + dstObjName;
			DefineMesh(instanceShapeName, baseMesh.GetName(), trans);
			break;
		}
		case TYPE_EXT_TRIANGLE_MOTION: {
			// Get the motion mesh
			auto& srcMotionMesh = static_cast<const ExtMotionTriangleMesh&>(srcMesh);
			auto& baseMesh = static_cast<const ExtTriangleMesh&>(
				srcMotionMesh.GetTriangleMesh()
			);

			// Create the new instance of the base mesh
			instanceShapeName = "InstanceMesh-" + dstObjName;
			DefineMesh(instanceShapeName, baseMesh.GetName(), trans);
			break;
		}
		default: {
			throw runtime_error("Unknown mesh type in Scene::DuplicateObject(): "
					+ ToString(srcMesh.GetType()));
		}
	}
	auto& newMesh = extMeshCache.GetExtMesh(instanceShapeName);

	// If the Null index was passed as ID, copy the ID of the source object
	const u_int objID = (dstObjID == 0xffffffff) ? srcObj.GetID() : dstObjID;

	auto dstObj = std::make_unique<SceneObject>(
		newMesh, srcObj.GetMaterial(), objID, srcObj.IsCameraInvisible(), srcObj.IsHoldout()
	);

	dstObj->SetName(dstObjName);
	auto [dstObjRef, oldObjPtr] = objDefs.DefineSceneObject(std::move(dstObj));

	// Check if it is a light source
	auto& mat = dstObjRef.GetMaterial();
	if (mat.IsLightSource()) {
		SDL_LOG(
			"The " << dstObjName << " object is a light sources with "
			<< dstObjRef.GetExtMesh().GetTotalTriangleCount() << " triangles"
		);

		objDefs.DefineIntersectableLights(lightDefs, dstObjRef);
	}

	editActions.AddActions(GEOMETRY_EDIT);
}

// Resolve the base triangle mesh of a source object (hoisted out of the
// per-instance loop: the mesh type switch and the cache lookup happen only
// once per source)
static ExtTriangleMesh &ResolveBaseTriangleMesh(SceneObject &srcObj, ExtMeshCache &extMeshCache) {
	auto& srcMesh = srcObj.GetExtMesh();

	const ExtTriangleMesh *baseMeshConst;
	switch (srcMesh.GetType()) {
		case TYPE_EXT_TRIANGLE:
			baseMeshConst = static_cast<const ExtTriangleMesh *>(&srcMesh);
			break;
		case TYPE_EXT_TRIANGLE_INSTANCE:
			baseMeshConst = &static_cast<const ExtTriangleMesh&>(
					static_cast<const ExtInstanceTriangleMesh&>(srcMesh).GetTriangleMesh()
				);
			break;
		case TYPE_EXT_TRIANGLE_MOTION:
			baseMeshConst = &static_cast<const ExtTriangleMesh&>(
					static_cast<const ExtMotionTriangleMesh&>(srcMesh).GetTriangleMesh()
				);
			break;
		default:
			throw runtime_error("Unknown mesh type in Scene::DuplicateObjects(): "
					+ ToString(srcMesh.GetType()));
	}
	// Non-const base mesh reference, fetched once for the whole batch
	return dynamic_cast<ExtTriangleMesh&>(
			extMeshCache.GetExtMesh(baseMeshConst->GetName()));
}

void Scene::DuplicateObjects(const std::string &srcObjName, const std::string &dstObjNamePrefix,
		const u_int count, const float *transMats, const u_int *objectIDs) {
	auto& srcObj = objDefs.GetSceneObject(srcObjName);
	auto& baseMesh = ResolveBaseTriangleMesh(srcObj, extMeshCache);

	DuplicateObjects(srcObj, baseMesh, dstObjNamePrefix, count, transMats, objectIDs);
}

// Builds one duplicate instance of srcObj (names, hashes, instance mesh,
// scene object). Shared by the per-source and batch-over-sources overloads.
static void BuildDuplicateInstance(SceneObject &srcObj, ExtTriangleMesh &baseMesh,
		const std::string &dstObjNamePrefix, const u_int inst,
		const float *transMats, const u_int *objectIDs,
		std::string &dstObjName, std::string &instShapeName,
		uint64_t &dstHash, uint64_t &instHash,
		ExtInstanceTriangleMeshUPtr &instMesh, SceneObjectUPtr &dstObj) {
	const u_int srcObjID = srcObj.GetID();
	auto &srcMat = srcObj.GetMaterial();
	const bool camInvisible = srcObj.IsCameraInvisible();

	// I have to transpose the matrix
	const float *transMat = transMats + 16 * inst;
	const Matrix4x4 mat(
			transMat[0], transMat[4], transMat[8], transMat[12],
			transMat[1], transMat[5], transMat[9], transMat[13],
			transMat[2], transMat[6], transMat[10], transMat[14],
			transMat[3], transMat[7], transMat[11], transMat[15]);
	const Transform trans(mat);

	const u_int objID = objectIDs ? objectIDs[inst] : 0xffffffff;

	dstObjName = dstObjNamePrefix + ToString(inst);
	instShapeName = "InstanceMesh-" + dstObjName;

	auto iMesh = std::make_unique<ExtInstanceTriangleMesh>(baseMesh, trans);
	iMesh->SetName(instShapeName);
	auto obj = std::make_unique<SceneObject>(
			*iMesh, srcMat, (objID == 0xffffffff) ? srcObjID : objID,
			camInvisible, srcObj.IsHoldout()
	);
	obj->SetName(dstObjName);

	dstHash = std::hash<std::string>{}(dstObjName);
	instHash = std::hash<std::string>{}(instShapeName);
	instMesh = std::move(iMesh);
	dstObj = std::move(obj);
}

void Scene::InsertDuplicateInstance(SceneObject &srcObj, const uint64_t instHash,
		const std::string &instName, ExtInstanceTriangleMeshUPtr &&instMesh,
		const uint64_t dstHash, const std::string &dstName, SceneObjectUPtr &&dstObj) {
	const u_int meshIndex = extMeshCache.DefineExtMeshNewHashed(
			instHash, instName, std::move(instMesh));
	const u_int objIndex = objDefs.DefineSceneObjectNewHashed(
			dstHash, dstName, std::move(dstObj));

	// Check if it is a light source
	if (srcObj.GetMaterial().IsLightSource()) {
		SceneObject &dstObjRef = objDefs.GetSceneObject(objIndex);
		SDL_LOG(
			"The " << dstObjRef.GetName() << " object is a light sources with "
			<< dstObjRef.GetExtMesh().GetTotalTriangleCount() << " triangles"
		);

		objDefs.DefineIntersectableLights(lightDefs, dstObjRef);
	}
}

void Scene::DuplicateObjects(const std::vector<std::string> &srcObjNames,
		const std::string &dstObjNameSuffix,
		const u_int count, const float *transMats, const u_int *objectIDs) {
	// Pre-resolve every source object and base mesh BEFORE any append: the
	// by-name lookups then run while the cache index tails are still empty
	// (pure binary search on the sorted prefix). Resolving per source during
	// the append loop instead would make each lookup merge the pending tail
	// into the growing sorted prefix (O(n) each) — quadratic over a batch of
	// hundreds of thousands of sources.
	const size_t srcCount = srcObjNames.size();
	std::vector<SceneObject *> srcObjs(srcCount);
	std::vector<ExtTriangleMesh *> baseMeshes(srcCount);
	std::vector<std::string> dstPrefixes(srcCount);
	for (size_t i = 0; i < srcCount; ++i) {
		srcObjs[i] = &objDefs.GetSceneObject(srcObjNames[i]);
		baseMeshes[i] = &ResolveBaseTriangleMesh(*srcObjs[i], extMeshCache);
		dstPrefixes[i] = srcObjNames[i] + dstObjNameSuffix;
	}

	// Phase A: ONE parallel region for the whole batch (srcCount * count
	// flattened items). Calling the per-source overload in a loop would
	// launch one tbb::parallel_for per source — hundreds of thousands of
	// tiny regions for submesh-part batches, each waking the whole worker
	// arena for only `count` items (measured on the birch scene: ~76 CPU-s
	// of dispatcher spin for 3.8s wall, real work ~12 CPU-s).
	const size_t total = srcCount * (size_t)count;
	std::vector<std::string> dstNames(total), instNames(total);
	std::vector<uint64_t> dstHashes(total), instHashes(total);
	std::vector<ExtInstanceTriangleMeshUPtr> instMeshes(total);
	std::vector<SceneObjectUPtr> dstObjs(total);
	const auto tA0 = std::chrono::steady_clock::now();
	tbb::parallel_for(tbb::blocked_range<size_t>(0, total),
		[&](const tbb::blocked_range<size_t> &r) {
			for (size_t i = r.begin(); i < r.end(); ++i) {
				const size_t srcIdx = i / count;
				const u_int inst = (u_int)(i - srcIdx * count);
				BuildDuplicateInstance(*srcObjs[srcIdx], *baseMeshes[srcIdx],
						dstPrefixes[srcIdx], inst, transMats, objectIDs,
						dstNames[i], instNames[i], dstHashes[i], instHashes[i],
						instMeshes[i], dstObjs[i]);
			}
		});
	const auto tA1 = std::chrono::steady_clock::now();

	// Phase B: serial bulk insert under one lock, flattened over all sources
	// (same order as before: source-major, instance-minor). The caches were
	// pre-reserved by ReserveDuplication and the names are unique by
	// construction, so the batch inserts skip the duplicate-check lookup.
	{
		std::lock_guard<std::recursive_mutex> lock(meshDefMtx);
		for (size_t i = 0; i < total; ++i) {
			const size_t srcIdx = i / count;
			InsertDuplicateInstance(*srcObjs[srcIdx], instHashes[i], instNames[i],
					std::move(instMeshes[i]), dstHashes[i], dstNames[i],
					std::move(dstObjs[i]));
		}
		// NOTE: no FinalizeBulk here — the caller (SceneImpl::DuplicateObjects)
		// finalizes once per batch
	}
	const auto tB1 = std::chrono::steady_clock::now();
	SDL_LOG("DuplicateObjects batch: " << total << " instances, phase A "
			<< std::chrono::duration<double>(tA1 - tA0).count() << "s, phase B "
			<< std::chrono::duration<double>(tB1 - tA1).count() << "s");

	editActions.AddActions(GEOMETRY_EDIT);
}

void Scene::DuplicateObjects(SceneObject &srcObj, ExtTriangleMesh &baseMesh,
		const std::string &dstObjNamePrefix,
		const u_int count, const float *transMats, const u_int *objectIDs) {

	// Phase A: build all per-instance names, instance meshes and scene objects
	// in parallel. This is pure per-instance work (no shared state): the
	// caches are only mutated in phase B below.
	std::vector<std::string> dstNames(count), instNames(count);
	std::vector<uint64_t> dstHashes(count), instHashes(count);
	std::vector<ExtInstanceTriangleMeshUPtr> instMeshes(count);
	std::vector<SceneObjectUPtr> dstObjs(count);
	tbb::parallel_for(tbb::blocked_range<u_int>(0, count),
		[&](const tbb::blocked_range<u_int> &r) {
			for (u_int i = r.begin(); i < r.end(); ++i)
				BuildDuplicateInstance(srcObj, baseMesh, dstObjNamePrefix, i,
						transMats, objectIDs, dstNames[i], instNames[i],
						dstHashes[i], instHashes[i], instMeshes[i], dstObjs[i]);
		});

	// Phase B: serial bulk insert under one lock. The caches were pre-reserved
	// by ReserveDuplication and the names are unique by construction, so the
	// batch inserts move the names and skip the duplicate-check lookup.
	{
		std::lock_guard<std::recursive_mutex> lock(meshDefMtx);
		for (u_int i = 0; i < count; ++i)
			InsertDuplicateInstance(srcObj, instHashes[i], instNames[i],
					std::move(instMeshes[i]), dstHashes[i], dstNames[i],
					std::move(dstObjs[i]));
		// NOTE: no FinalizeBulk here — this runs once per source object and
		// the caller (SceneImpl::DuplicateObjects) finalizes once per batch
	}

	editActions.AddActions(GEOMETRY_EDIT);
}

void Scene::DuplicateObject(const std::string &srcObjName, const std::string &dstObjName,
		const MotionSystem &ms, const u_int dstObjID) {
	auto& srcObj = objDefs.GetSceneObject(srcObjName);

	// Check the type of mesh
	std::string motionShapeName;

	auto& srcMesh = srcObj.GetExtMesh();
	switch (srcMesh.GetType()) {
		case TYPE_EXT_TRIANGLE: {
			// Create an instance of the mesh
			motionShapeName = "MotionMesh-" + dstObjName;
			DefineMesh(motionShapeName, srcMesh.GetName(), ms);
			break;
		}
		case TYPE_EXT_TRIANGLE_INSTANCE: {
			// Get the instanced mesh
			auto& srcInstanceMesh = static_cast<const ExtInstanceTriangleMesh&>(srcMesh);
			auto& baseMesh = static_cast<const ExtTriangleMesh&>(srcInstanceMesh.GetTriangleMesh());

			// Create the new instance of the base mesh
			motionShapeName = "MotionMesh-" + dstObjName;
			DefineMesh(motionShapeName, baseMesh.GetName(), ms);
			break;
		}
		case TYPE_EXT_TRIANGLE_MOTION: {
			// Get the motion mesh
			auto& srcMotionMesh = static_cast<const ExtMotionTriangleMesh&>(srcMesh);
			auto& baseMesh = static_cast<const ExtTriangleMesh&>(srcMotionMesh.GetTriangleMesh());

			// Create the new instance of the base mesh
			motionShapeName = "MotionMesh-" + dstObjName;
			DefineMesh(motionShapeName, baseMesh.GetName(), ms);
			break;
		}
		default:
			throw runtime_error(
				"Unknown mesh type in Scene::DuplicateObject(): "
				+ ToString(srcMesh.GetType())
			);
	}
	auto& newMesh = extMeshCache.GetExtMesh(motionShapeName);

	// If the Null index was passed as ID, copy the ID of the source object
	const u_int objID = (dstObjID == 0xffffffff) ? srcObj.GetID() : dstObjID;

	auto dstObj = std::make_unique<SceneObject>(
		newMesh, srcObj.GetMaterial(), objID, srcObj.IsCameraInvisible(), srcObj.IsHoldout()
	);
	dstObj->SetName(dstObjName);
	auto [dstObjRef, oldObjPtr] = objDefs.DefineSceneObject(std::move(dstObj));

	// Check if it is a light source
	MaterialConstRef mat = dstObjRef.GetMaterial();
	if (mat.IsLightSource()) {
		SDL_LOG("The " << dstObjName << " object is a light sources with " << dstObjRef.GetExtMesh().GetTotalTriangleCount() << " triangles");

		objDefs.DefineIntersectableLights(lightDefs, dstObjRef);
	}

	editActions.AddActions(GEOMETRY_EDIT);
}
// vim: autoindent noexpandtab tabstop=4 shiftwidth=4

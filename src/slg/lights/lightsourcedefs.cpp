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

#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <boost/algorithm/string/predicate.hpp>

#include "slg/lights/light.h"
#include "slg/scene/scene.h"
#include "slg/lights/trianglelight.h"
#include "slg/lights/strategies/logpower.h"
#include "slg/usings.h"

using namespace std;
using namespace luxrays;
using namespace slg;

//------------------------------------------------------------------------------
// Mesh light parts
//
// An exporter can split one mesh in several submeshes of the same Shape (e.g.
// at UV seams and sharp edges) and define one scene object for each of them.
// They are still one light: emission.power has to be distributed over the area
// of all the parts, otherwise each part emits the full power.
//------------------------------------------------------------------------------

namespace {

const string &GetBaseShapeName(const ExtMesh &mesh) {
	switch (mesh.GetType()) {
		case TYPE_EXT_TRIANGLE_INSTANCE:
			return static_cast<const ExtTriangleMesh &>(
				static_cast<const ExtInstanceTriangleMesh &>(mesh).GetTriangleMesh()).GetShapeName();
		case TYPE_EXT_TRIANGLE_MOTION:
			return static_cast<const ExtTriangleMesh &>(
				static_cast<const ExtMotionTriangleMesh &>(mesh).GetTriangleMesh()).GetShapeName();
		default:
			return mesh.GetShapeName();
	}
}

// Parts of the same light have the same Shape, material and transformation.
// The transformation tells the instances of a Shape apart.
string GetMeshLightKey(const string &shapeName, const Material &mat, const Matrix4x4 &m) {
	const Material *matPtr = &mat;

	string key(shapeName);
	key.append(reinterpret_cast<const char *>(&matPtr), sizeof(matPtr));
	key.append(reinterpret_cast<const char *>(m.m), sizeof(m.m));
	return key;
}

}

//------------------------------------------------------------------------------
// LightSourceDefinitions
//------------------------------------------------------------------------------

LightSourceDefinitions::LightSourceDefinitions() :
	lightTypeCount(LIGHT_SOURCE_TYPE_COUNT, 0)
{
	emitLightStrategy = std::make_unique<LightStrategyLogPower>();
	illuminateLightStrategy = std::make_unique<LightStrategyLogPower>();
	infiniteLightStrategy = std::make_unique<LightStrategyLogPower>();
	lightGroupCount = 1;
}

LightSourceDefinitions::~LightSourceDefinitions() {
}

/// Insert a new light source in the container
///
/// If a light source with the same name already exists in the container,
/// it is extracted and returned.
LightSourceUPtr LightSourceDefinitions::DefineLightSource(LightSourceUPtr&& newLight) {
	const string &name = newLight->GetName();

	auto e = lightsByName.find(name);

	if (e != lightsByName.end()) {
		// Light source already exists
		auto oldLight = std::move(e->second);

		// Update name/LightSource definition
		lightsByName.erase(e);
		lightsByName[name] = std::move(newLight);
		return oldLight;
	} else {
		// Add the new LightSource
		lightsByName[name] = std::move(newLight);
		return LightSourceUPtr();
	}
}

bool LightSourceDefinitions::IsLightSourceDefined(const std::string &name) const {
	return (lightsByName.count(name) > 0);
}

LightSourceConstRef LightSourceDefinitions::GetLightSource(const string &name) const {
	// Check if the LightSource has been already defined
	auto e = lightsByName.find(name);

	if (e == lightsByName.end())
		throw runtime_error("Reference to an undefined LightSource in LightSourceDefinitions::GetLightSource(): " + name);

	return *e->second;
}

LightSourceRef LightSourceDefinitions::GetLightSource(const string &name) {
	// Check if the LightSource has been already defined
	auto e = lightsByName.find(name);

	if (e == lightsByName.end())
		throw runtime_error("Reference to an undefined LightSource in LightSourceDefinitions::GetLightSource(): " + name);

	return *e->second;
}

LightSourceConstPtr LightSourceDefinitions::GetLightSourcePtr(const string &name) const {
	// Check if the LightSource has been already defined
	auto e = lightsByName.find(name);

	if (e == lightsByName.end())
		throw runtime_error("Reference to an undefined LightSource in LightSourceDefinitions::GetLightSource(): " + name);

	return LightSourceConstPtr(e->second.get());
}

LightSourcePtr LightSourceDefinitions::GetLightSourcePtr(const string &name) {
	// Check if the LightSource has been already defined
	auto e = lightsByName.find(name);

	if (e == lightsByName.end())
		throw runtime_error("Reference to an undefined LightSource in LightSourceDefinitions::GetLightSource(): " + name);

	return LightSourcePtr(e->second.get());
}

TriangleLightConstRef LightSourceDefinitions::GetLightSourceByMeshAndTriIndex(const u_int meshIndex, const u_int triIndex) const {
	const u_int offset = lightIndexOffsetByMeshIndex[meshIndex];
	const u_int lightIndex = lightIndexByTriIndex[offset + triIndex];

	return static_cast<TriangleLightConstRef>(lights[lightIndex].get());
}

vector<string> LightSourceDefinitions::GetLightSourceNames() const {
	vector<string> names;
	names.reserve(lights.size());
	for (auto const &e : lightsByName)
		names.push_back(e.first);

	return names;
}

LightSourceUPtr LightSourceDefinitions::DeleteLightSource(const string &name) {
	auto e = lightsByName.find(name);

	if (e == lightsByName.end())
		throw runtime_error("Reference to an undefined LightSource in LightSourceDefinitions::DeleteLightSource(): " + name);


	auto oldLight = std::move(e->second);
	lightsByName.erase(e);
	return oldLight;
}


std::vector<LightSourceUPtr> LightSourceDefinitions::DeleteLightSourceStartWith(
	const string &namePrefix
) {
	std::vector<LightSourceUPtr> oldLights;

	// Build the list of lights to delete
	std::vector<string> nameList;
	for (auto const &e : lightsByName) {
		const string &name = e.first;

		if (name.starts_with(namePrefix))
			nameList.push_back(name);
	}

	// Remove the lights from the container and return the removed lights
	for (auto const &name : nameList) {
		auto oldLight = DeleteLightSource(name);
		oldLights.push_back(std::move(oldLight));
	}
	return oldLights;
}


std::vector<LightSourceUPtr> LightSourceDefinitions::DeleteLightSourceByMaterial(
	MaterialConstRef mat
) {
	std::vector<LightSourceUPtr> oldLights;

	// Build the list of lights to delete
	std::vector<string> nameList;
	for (auto const &e : lightsByName) {
		const string &name = e.first;
		auto& l = *e.second;

		if (
			l.GetType() == TYPE_TRIANGLE
			&& (static_cast<const TriangleLight&>(l)).lightMaterial == &mat
		) {
			nameList.push_back(name);
		}
	}

	// Remove the lights from the container and return the removed lights
	for (auto const &name : nameList) {
		auto oldLight = DeleteLightSource(name);
		oldLights.push_back(std::move(oldLight));
	}
	return oldLights;
}

void LightSourceDefinitions::SetLightStrategy(const luxrays::Properties &props) {
	if (LightStrategy::GetType(props) != emitLightStrategy->GetType()) {
		emitLightStrategy = LightStrategy::FromProperties(props);
	}

	if (LightStrategy::GetType(props) != illuminateLightStrategy->GetType()) {
		illuminateLightStrategy = LightStrategy::FromProperties(props);
	}

	if (LightStrategy::GetType(props) != infiniteLightStrategy->GetType()) {
		infiniteLightStrategy = LightStrategy::FromProperties(props);
	}
}

void LightSourceDefinitions::UpdateVolumeReferences(
	VolumeConstRef oldVol, VolumeRef newVol
) {
	for (auto const &e : lightsByName) {
		auto& l = *e.second;

		l.UpdateVolumeReferences(oldVol, newVol);
	}

}

void LightSourceDefinitions::Preprocess(SceneConstRef scene, const bool useRTMode) {
	// Update lightGroupCount, envLightSources, intersectableLightSources,
	// lightIndexOffsetByMeshIndex, lightsDistribution, etc.

//	const double start = WallClockTime();
	SLG_LOG("Preprocessing light source definitions");

	lightGroupCount = 0;
	lights.clear();
	intersectableLightSources.clear();
	envLightSources.clear();
	fill(lightTypeCount.begin(), lightTypeCount.end(), 0);
	// To accelerate the light pointer to light index lookup
	robin_hood::unordered_flat_map<
		const LightSource *,
		u_int
	> light2indexLookupAccel;

	u_int i = 0;
	for (auto const &e : lightsByName) {
		auto& l = *e.second;

		// Initialize the light source index
		l.lightSceneIndex = i;
		light2indexLookupAccel[&l] = i;

		// Update the light group count
		lightGroupCount = Max(lightGroupCount, l.GetID() + 1);

		// Update the light type count
		++lightTypeCount[l.GetType()];

		// Update the list of all lights
		lights.push_back(l);

		// Update the list of env. lights
		if (l.IsEnvironmental())
			envLightSources.push_back(static_cast<EnvLightSourceRef>(l));

		// Update the list of triangle lights
		try {
			auto& tl = dynamic_cast<TriangleLightRef>(l);
			intersectableLightSources.push_back(tl);
			tl.meshIndex = scene.GetObjects().GetSceneObjectIndex(*tl.sceneObject);
		} catch (std::bad_cast&) {}

		++i;
	}

//	const double end1 = WallClockTime();
//	SLG_LOG("Light step #1 preprocessing time: " << (end1 - start) << "secs");

	for(u_int i = 0; i < lights.size(); ++i) {
		try {
			auto& tl = dynamic_cast<TriangleLightRef>(lights[i].get());
			intersectableLightSources.push_back(tl);
			tl.meshIndex = scene.GetObjects().GetSceneObjectIndex(*tl.sceneObject);
		} catch(std::bad_cast&) {}
	}

//	const double end2 = WallClockTime();
//	SLG_LOG("Light step #2 preprocessing time: " << (end2 - end1) << "secs");

	// Build 2 tables to go from mesh index and triangle index to light index
	lightIndexOffsetByMeshIndex.resize(scene.GetObjects().GetSize());
	lightIndexByTriIndex.clear();

	// Step #1: initialize lightIndexOffsetByMeshIndex and set the lightIndexByTriIndex size

	const u_int meshCount = scene.GetObjects().GetSize();
	for (u_int meshIndex = 0; meshIndex < meshCount; ++meshIndex) {
		auto& so = scene.GetObjects().GetSceneObject(meshIndex);
		auto& mat = so.GetMaterial();
		bool isLightSource = mat.IsLightSource();

		if (so.GetMaterial().IsLightSource()) {
			lightIndexOffsetByMeshIndex[meshIndex] = lightIndexByTriIndex.size();

			auto& mesh = so.GetExtMesh();
			lightIndexByTriIndex.resize(lightIndexByTriIndex.size() + mesh.GetTotalTriangleCount());
		} else
			lightIndexOffsetByMeshIndex[meshIndex] = NULL_INDEX;
	}

	// Step #2: initializelightIndexByTriIndex in parallel (to speed up the
	// execution in case of large number of light sources)

	#pragma omp parallel for
	for (
			// Visual C++ 2013 supports only OpenMP 2.5
#if _OPENMP >= 200805
			unsigned
#endif
			int meshIndex = 0; meshIndex < meshCount; ++meshIndex) {
		auto& so = scene.GetObjects().GetSceneObject(meshIndex);

		if (so.GetMaterial().IsLightSource()) {
			auto& mesh = so.GetExtMesh();
			const string prefix = Scene::EncodeTriangleLightNamePrefix(so.GetName());
			for (u_int triIndex = 0; triIndex < mesh.GetTotalTriangleCount(); ++triIndex) {
				const string lightName = prefix + ToString(triIndex);

				lightIndexByTriIndex[lightIndexOffsetByMeshIndex[meshIndex] + triIndex] =
						light2indexLookupAccel[&GetLightSource(lightName)];
			}
		}
	}

//	const double end3 = WallClockTime();
//	SLG_LOG("Light step #3 preprocessing time: " << (end3 - end2) << "secs");

	// Distribute emission.power over all the parts of a mesh light

	struct MeshLight {
		float area = 0.f;
		std::vector<u_int> parts;
	};
	std::unordered_map<string, MeshLight> meshLights;
	for (u_int meshIndex = 0; meshIndex < meshCount; ++meshIndex) {
		auto& so = scene.GetObjects().GetSceneObject(meshIndex);
		auto& mat = so.GetMaterial();
		if (!mat.IsLightSource())
			continue;

		auto& mesh = so.GetExtMesh();
		const string &shapeName = GetBaseShapeName(mesh);
		if (shapeName.empty())
			continue;

		const Transform localToWorld = mesh.GetLocal2World(0.f);
		MeshLight &meshLight = meshLights[GetMeshLightKey(shapeName, mat, localToWorld.m)];
		meshLight.area += mesh.GetMeshArea(localToWorld);
		meshLight.parts.push_back(meshIndex);
	}

	// Set also for the lights with a single part: they could have had more
	// parts before a scene edit
	std::vector<float> meshLightAreas(meshCount, 0.f);
	for (const auto &[key, meshLight] : meshLights) {
		for (const u_int meshIndex : meshLight.parts)
			meshLightAreas[meshIndex] = meshLight.area;
	}
	if (!meshLights.empty()) {
		for (TriangleLight &tl : intersectableLightSources) {
			const float area = meshLightAreas[tl.meshIndex];
			if (area > 0.f)
				tl.SetMeshArea(area);
		}
	}

	// I need to check all volume definitions for radiance group usage too
	for (u_int i = 0; i < scene.GetMaterials().GetSize(); ++i) {
		auto& mat = scene.GetMaterials().GetMaterial(i);

		// The emission without light sources is not in the list of lights
		if (mat.IsEmissionWithoutLight())
			lightGroupCount = Max(lightGroupCount, mat.GetLightID() + 1);

		try {
			auto& vol = dynamic_cast<VolumeConstRef>(mat);
			if (vol.HasVolumeEmissionTexture()) {
				// Update the light group count
				lightGroupCount = Max(lightGroupCount, vol.GetVolumeLightID() + 1);
			}
		}
		catch(std::bad_cast&) { /* Not a volume: pass */}

	}
	//SLG_LOG("Radiance group count: " << lightGroupCount);

//	const double end4 = WallClockTime();
//	SLG_LOG("Light step #4 preprocessing time: " << (end4 - end3) << "secs");

	// Build the light strategy
	if (lights.size() > 1024) {
		// Use a multi-thread initialization for large number of light sources
		std::thread emitLightStrategyThread([this, &scene, useRTMode]() {
			emitLightStrategy->Preprocess(scene, TASK_EMIT, useRTMode);
		});
		std::thread illuminateLightStrategyThread([this, &scene, useRTMode]() {
			illuminateLightStrategy->Preprocess(scene, TASK_ILLUMINATE, useRTMode);
		});
		std::thread infiniteLightStrategyThread([this, &scene, useRTMode]() {
			infiniteLightStrategy->Preprocess(scene, TASK_INFINITE_ONLY, useRTMode);
		});

		emitLightStrategyThread.join();
		illuminateLightStrategyThread.join();
		infiniteLightStrategyThread.join();
	} else {
		emitLightStrategy->Preprocess(scene, TASK_EMIT, useRTMode);
		illuminateLightStrategy->Preprocess(scene, TASK_ILLUMINATE, useRTMode);
		infiniteLightStrategy->Preprocess(scene, TASK_INFINITE_ONLY, useRTMode);
	}

//	const double end5 = WallClockTime();
//	SLG_LOG("Light step #5 preprocessing time: " << (end5 - end4) << "secs");

//	const double endTotal = WallClockTime();
//	SLG_LOG("Light total preprocessing time: " << (endTotal - start) << "secs");
}

void LightSourceDefinitions::UpdateVisibilityMaps(SceneConstRef scene, const bool useRTMode) {
	// Build visibility maps for Env. lights
	for (EnvLightSource& envLight : GetEnvLightSources())
		envLight.UpdateVisibilityMap(scene, useRTMode);
}
// vim: autoindent noexpandtab tabstop=4 shiftwidth=4

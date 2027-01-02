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

#include "slg/engines/oclrenderengine.h"

#include "luxrays/core/device.h"
#include "luxrays/devices/cudadevice.h"
#include "luxrays/core/intersectiondevice.h"
#include "luxrays/utils/thread.h"
#include <functional>
#include <memory>
#include <unordered_set>
#if !defined(LUXRAYS_DISABLE_OPENCL)
#include "luxrays/devices/ocldevice.h"
#include "luxrays/devices/cudadevice.h"
#include "luxrays/core/geometry/ray.h"
#include "luxrays/core/geometry/triangle.h"
#include "luxrays/utils/strutils.h"

#endif


using namespace std;
using namespace luxrays;
using namespace slg;

//------------------------------------------------------------------------------
// OCLRenderEngine
//------------------------------------------------------------------------------

OCLRenderEngine::OCLRenderEngine(RenderConfigRef rcfg,
		const bool supportsNativeThreads) : RenderEngine(rcfg) {
#if !defined(LUXRAYS_DISABLE_OPENCL)
	auto& cfg = renderConfig.GetConfig();

	const bool useCPUs = cfg.Get(GetDefaultProps()->Get("opencl.cpu.use")).Get<bool>();
	const bool useGPUs = cfg.Get(GetDefaultProps()->Get("opencl.gpu.use")).Get<bool>();

	// 0 means use the value suggested by the OpenCL driver
	const u_int forceCPUWorkSize = cfg.Get(GetDefaultProps()->Get("opencl.cpu.workgroup.size")).Get<u_int>();
	// 0 means use the value suggested by the OpenCL driver
	// Note: I'm using 32 because some driver (i.e. NVIDIA) suggests a value and than
	// throws a clEnqueueNDRangeKernel(CL_OUT_OF_RESOURCES)
	const u_int forceGPUWorkSize = cfg.Get(GetDefaultProps()->Get("opencl.gpu.workgroup.size")).Get<u_int>();

	const string oclDeviceConfig = cfg.Get(GetDefaultProps()->Get("opencl.devices.select")).Get<string>();
	const string cudaOptixDeviceConfig = cfg.Get(GetDefaultProps()->Get("cuda.optix.devices.select")).Get<string>();

	const bool useOutOfCoreMemory = cfg.Get(Property("opencl.outofcore.enable")(false)).Get<bool>();
	ctx->SetUseOutOfCoreBuffers(useOutOfCoreMemory);

	useFilmOutOfCoreMemory = cfg.Get(Property("opencl.outofcore.film.enable")(false)).Get<bool>();

	//--------------------------------------------------------------------------
	// Get OpenCL device descriptions
	//--------------------------------------------------------------------------

	auto oclDescs = ctx->GetAvailableDeviceDescriptions();
	DeviceDescription::Filter(DEVICE_TYPE_OPENCL_ALL, oclDescs);

	auto cudaDescs = ctx->GetAvailableDeviceDescriptions();
	DeviceDescription::Filter(DEVICE_TYPE_CUDA_ALL, cudaDescs);

	DeviceDescriptions descs;
	descs.insert(descs.end(), oclDescs.begin(), oclDescs.end());
	descs.insert(descs.end(), cudaDescs.begin(), cudaDescs.end());

	// Device info
	bool haveSelectionString = (oclDeviceConfig.length() > 0);
	if (haveSelectionString && (oclDeviceConfig.length() != descs.size())) {
		stringstream ss;
		ss
			<< "Hardware device selection string has the wrong length, "
			<< "must be " << descs.size()
			<< " (" << descs << ")"
			<< " instead of " << oclDeviceConfig.length()
			<< " (" << oclDeviceConfig << ")";
		throw runtime_error(ss.str().c_str());
	}

	//--------------------------------------------------------------------------
	// Lower-bound estimate of the device memory the engine needs (film +
	// per-task buffers + scene geometry). Used to skip OpenCL devices whose
	// driver-reported capacity is clearly insufficient. Nothing is allocated
	// to probe a device: capacity is read with clGetDeviceInfo only.
	//--------------------------------------------------------------------------
	const u_int filmWidth = cfg.Get(Property("film.width")(640)).Get<u_int>();
	const u_int filmHeight = cfg.Get(Property("film.height")(480)).Get<u_int>();
	const size_t filmPixels = (size_t)filmWidth * filmHeight;
	// Film pixel (radiance float3 + alpha float) + per-task ray/hit buffers
	size_t memNeed = filmPixels * (4 * sizeof(float) + sizeof(Ray) + sizeof(RayHit));
	size_t largestBuffer = filmPixels * 4 * sizeof(float);

	// Instances share the vertices and the triangles of their base mesh: count
	// each base mesh only once.
	size_t totalVerts = 0, totalTris = 0;
	std::unordered_set<const ExtMesh *> countedMeshes;
	const auto &meshes = renderConfig.GetScene().GetExtMeshes();
	for (u_int m = 0; m < meshes.GetSize(); ++m) {
		const ExtMesh *mesh = &meshes.GetExtMesh(m);
		if (mesh->GetType() == TYPE_EXT_TRIANGLE_INSTANCE)
			mesh = &static_cast<const ExtInstanceTriangleMesh *>(mesh)->GetExtTriangleMesh();
		else if (mesh->GetType() == TYPE_EXT_TRIANGLE_MOTION)
			mesh = &static_cast<const ExtMotionTriangleMesh *>(mesh)->GetExtTriangleMesh();

		if (countedMeshes.insert(mesh).second) {
			totalVerts += mesh->GetTotalVertexCount();
			totalTris += mesh->GetTotalTriangleCount();
		}
	}
	const size_t vertsBytes = totalVerts * sizeof(Point);
	const size_t trisBytes = totalTris * sizeof(Triangle);
	memNeed += vertsBytes + 3 * trisBytes; // triangles + per-triangle normals/UVs/etc.
	largestBuffer = std::max(largestBuffer, std::max(vertsBytes, trisBytes));

	bool hasCUDADevice = false;
	size_t cudaDeviceCount = 0;
	for (size_t i = 0; i < descs.size(); ++i) {
		DeviceDescriptionRef desc = descs[i];

		bool selected = false;
		if (haveSelectionString) {
			if (oclDeviceConfig.at(i) == '1') {
				if (desc.GetType() & (DEVICE_TYPE_OPENCL_GPU | DEVICE_TYPE_CUDA_GPU))
					desc.SetForceWorkGroupSize(forceGPUWorkSize);
				else if (desc.GetType() & DEVICE_TYPE_OPENCL_CPU)
					desc.SetForceWorkGroupSize(forceCPUWorkSize);

				selectedDeviceDescs.push_back(desc);
				selected = true;
			}
		} else {
			if ((useCPUs && (desc.GetType() & DEVICE_TYPE_OPENCL_CPU)) ||
					(useGPUs && desc.GetType() & (DEVICE_TYPE_OPENCL_GPU | DEVICE_TYPE_CUDA_GPU))) {
				if (desc.GetType() & (DEVICE_TYPE_OPENCL_GPU | DEVICE_TYPE_CUDA_GPU))
					desc.SetForceWorkGroupSize(forceGPUWorkSize);
				else if (desc.GetType() & DEVICE_TYPE_OPENCL_CPU)
					desc.SetForceWorkGroupSize(forceCPUWorkSize);

				selectedDeviceDescs.push_back(desc);
				selected = true;
			}
		}

		// Skip OpenCL devices that cannot hold the memory the engine needs.
		// The check uses only driver-reported limits (CL_DEVICE_GLOBAL_MEM_SIZE
		// / CL_DEVICE_MAX_MEM_ALLOC_SIZE) and the estimate above; a 20% headroom
		// is kept for driver-internal allocations.
		if (selected && (desc.GetType() & DEVICE_TYPE_OPENCL_ALL)) {
			auto &oclDesc = dynamic_cast<OpenCLDeviceDescription &>(desc);
			const size_t maxMem = oclDesc.GetMaxMemory();
			const size_t maxAlloc = oclDesc.GetMaxMemoryAllocSize();

			if (memNeed > maxMem * 4 / 5 || largestBuffer > maxAlloc) {
				SLG_LOG("Skipping OpenCL device '" << desc.GetName()
					<< "': insufficient device memory (need ~" << ToMemString(memNeed)
					<< ", largest buffer " << ToMemString(largestBuffer)
					<< "; device has " << ToMemString(maxMem)
					<< ", max single alloc " << ToMemString(maxAlloc) << ")");
				selectedDeviceDescs.pop_back();
				selected = false;
			}
		}

		if (selected && (desc.GetType() & DEVICE_TYPE_CUDA_ALL)) {
			hasCUDADevice = true;
			++cudaDeviceCount;
		}
	}
	
#if !defined(LUXRAYS_DISABLE_CUDA)
	if (!haveSelectionString && hasCUDADevice) {
		// If there is, at least, a CUDA device available, use only CUDA devices
		DeviceDescription::Filter(DEVICE_TYPE_CUDA_ALL, selectedDeviceDescs);
	}

	// Enable/Disable Optix according cuda.optix.devices.select string
	if ((cudaDeviceCount > 0) && (cudaOptixDeviceConfig.length() > 0)) {
		size_t cudaDeviceIndex = 0;
		for (size_t i = 0; i < descs.size(); ++i) {
			DeviceDescriptionRef desc = descs[i];

			if (desc.GetType() & DEVICE_TYPE_CUDA_ALL) {
				auto& cudaDesc = dynamic_cast<luxrays::CUDADeviceDescriptionRef>(desc);

				const char &v = cudaOptixDeviceConfig.at(cudaDeviceIndex++);

				if (v == '1') {
					cudaDesc.SetCUDAUseOptix(true);
				} else if (v == '0') {
					cudaDesc.SetCUDAUseOptix(false);
				} else if (v == 'A') {
					// Use the default setting
				}
			}
		}
	}
#endif

	oclRenderThreadCount = selectedDeviceDescs.size();
#endif

	if (selectedDeviceDescs.size() == 0)
		throw runtime_error("No hardware device selected or available");

#if !defined(LUXRAYS_DISABLE_OPENCL)
	if (supportsNativeThreads) {
		//----------------------------------------------------------------------
		// Get native device descriptions
		//----------------------------------------------------------------------

		auto nativeDescs = ctx->GetAvailableDeviceDescriptions();
		DeviceDescription::Filter(DEVICE_TYPE_NATIVE, nativeDescs);
		nativeDescs.erase(std::next(nativeDescs.begin()), nativeDescs.end());  // Keep only 1st

		nativeRenderThreadCount = cfg.Get(GetDefaultProps()->Get("opencl.native.threads.count")).Get<u_int>();
		if (nativeRenderThreadCount > 0)
			selectedDeviceDescs.resize(selectedDeviceDescs.size() + nativeRenderThreadCount, nativeDescs[0]);
	} else
		nativeRenderThreadCount = 0;
#endif
}

PropertiesUPtr OCLRenderEngine::ToProperties(const Properties &cfg) {
	PropertiesUPtr props = std::make_unique<Properties>();
	*props <<
				cfg.Get(GetDefaultProps()->Get("opencl.cpu.use")) <<
			cfg.Get(GetDefaultProps()->Get("opencl.gpu.use")) <<
			cfg.Get(GetDefaultProps()->Get("opencl.cpu.workgroup.size")) <<
			cfg.Get(GetDefaultProps()->Get("opencl.gpu.workgroup.size")) <<
			cfg.Get(GetDefaultProps()->Get("opencl.devices.select")) <<
			cfg.Get(GetDefaultProps()->Get("opencl.native.threads.count")) <<
			cfg.Get(GetDefaultProps()->Get("opencl.outofcore.enable")) <<
			cfg.Get(GetDefaultProps()->Get("cuda.optix.devices.select"));
	return props;
}

PropertiesUPtr OCLRenderEngine::GetDefaultProps() {
	auto props = std::make_unique<Properties>();
	*props <<
			RenderEngine::GetDefaultProps() <<
			Property("opencl.cpu.use")(false) <<
			Property("opencl.gpu.use")(true) <<
#if defined(__APPLE__)	
			Property("opencl.cpu.workgroup.size")(1) <<
#else
			Property("opencl.cpu.workgroup.size")(0) <<
#endif
			Property("opencl.gpu.workgroup.size")(32) <<
			Property("opencl.devices.select")("") <<
			Property("opencl.splitkernels.enable")(true) <<
			Property("opencl.native.threads.count")((u_int)GetHardwareThreadCount()) <<
			Property("opencl.outofcore.enable")(false) <<
			Property("cuda.optix.devices.select")("");

	return props;
}
// vim: autoindent noexpandtab tabstop=4 shiftwidth=4

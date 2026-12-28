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

#if !defined(LUXRAYS_DISABLE_OPENCL)

#include <mutex>
#include <boost/lexical_cast.hpp>

#include "luxrays/core/geometry/transform.h"
#include "luxrays/core/randomgen.h"
#include "luxrays/utils/ocl.h"
#include "luxrays/devices/ocldevice.h"
#include "luxrays/kernels/kernels.h"

#include "slg/slg.h"
#include "slg/kernels/kernels.h"
#include "slg/renderconfig.h"
#include "slg/engines/pathocl/pathocl.h"

using namespace std;
using namespace luxrays;
using namespace slg;
using namespace std::literals::chrono_literals;

//------------------------------------------------------------------------------
// PathOCLRenderThread
//------------------------------------------------------------------------------

PathOCLOpenCLRenderThread::PathOCLOpenCLRenderThread(const u_int index,
		HardwareIntersectionDeviceRef device, PathOCLRenderEngine *re) :
		PathOCLBaseOCLRenderThread(index, device, re) {
}

PathOCLOpenCLRenderThread::~PathOCLOpenCLRenderThread() {
}

void PathOCLOpenCLRenderThread::GetThreadFilmSize(u_int *filmWidth, u_int *filmHeight,
		u_int *filmSubRegion) {
	PathOCLRenderEngine *engine = (PathOCLRenderEngine *)renderEngine;
	FilmConstRef engineFilm = engine->GetFilm();

	*filmWidth = engineFilm.GetWidth();
	*filmHeight = engineFilm.GetHeight();

	const u_int *subRegion = engineFilm.GetSubRegion();
	filmSubRegion[0] = subRegion[0];
	filmSubRegion[1] = subRegion[1];
	filmSubRegion[2] = subRegion[2];
	filmSubRegion[3] = subRegion[3];
}

void PathOCLOpenCLRenderThread::StartRenderThread() {
	PathOCLRenderEngine *engine = (PathOCLRenderEngine *)renderEngine;

	// I have to load the start film otherwise it is overwritten at the first
	// merge of all thread films
	if (engine->hasStartFilm && (threadIndex == 0))
		threadFilms[0]->GetFilm().AddFilm(engine->GetFilm());

	PathOCLBaseOCLRenderThread::StartRenderThread();
}

static void PGICUpdateCallBack(CompiledScene *compiledScene) {
	compiledScene->RecompilePhotonGI();
}

void PathOCLOpenCLRenderThread::RenderThreadImpl(std::stop_token stop_token) {
	// A device-side failure (e.g. CL_OUT_OF_RESOURCES from insufficient device
	// memory) must not abort the whole process: stop this render thread and let
	// the other devices continue
	try {
	//SLG_LOG("[PathOCLRenderThread::" << threadIndex << "] Rendering thread started");

	PathOCLRenderEngine *engine = (PathOCLRenderEngine *)renderEngine;
	const u_int taskCount = engine->taskCount;

	intersectionDevice.PushThreadCurrentDevice();

	//----------------------------------------------------------------------
	// Execute initialization kernels
	//----------------------------------------------------------------------

	// Clear the frame buffer
	const u_int filmPixelCount = threadFilms[0]->GetFilm().GetWidth() * threadFilms[0]->GetFilm().GetHeight();
	intersectionDevice.EnqueueKernel(filmClearKernel,
		HardwareDeviceRange(RoundUp<u_int>(filmPixelCount, filmClearWorkGroupSize)),
		HardwareDeviceRange(filmClearWorkGroupSize));

	// Initialize random number generator seeds
	intersectionDevice.EnqueueKernel(initSeedKernel,
			HardwareDeviceRange(engine->taskCount), HardwareDeviceRange(initWorkGroupSize));

	// Initialize the tasks buffer
	intersectionDevice.EnqueueKernel(initKernel,
			HardwareDeviceRange(engine->taskCount), HardwareDeviceRange(initWorkGroupSize));

	// Check if I have to load the start film
	if (engine->hasStartFilm && (threadIndex == 0))
		threadFilms[0]->SendFilm(intersectionDevice);

	//----------------------------------------------------------------------
	// Rendering loop
	//----------------------------------------------------------------------

	// The film refresh time target
	const double targetTime = 0.2; // 200ms

	u_int iterations = 4;
	u_int totalIterations = 0;

	double totalTransferTime = 0.0;
	double totalKernelTime = 0.0;

	const std::function<void()> pgicUpdateCallBack = std::bind(PGICUpdateCallBack, engine->compiledScene);

	// Sobol bucket-cycle tracking for a clean halt: when the halt condition
	// fires, finish the current bucket cycle before stopping, so the tail
	// positions of the bucket currently being dealt are not left without
	// their last sample (visible as a regular grid of black pixels when the
	// halt lands one transfer early)
	bool haltCyclePending = false;
	u_int haltCyclePass = 0;
	u_int sobolBucketCount = 0;

	// slg::ocl::SobolSamplerSharedData layout: seedBase, bucketIndex, filmRegionPixelCount
	const auto readSobolBucketIndex = [&]() -> u_int {
		u_int sharedHdr[3];
		intersectionDevice.EnqueueReadBuffer(samplerSharedDataBuff, CL_TRUE, sizeof(sharedHdr), sharedHdr);
		return sharedHdr[1];
	};
	const auto computeSobolBucketCount = [&]() -> u_int {
		const u_int bucketSize = engine->oclSampler->sobol.bucketSize;
		const u_int tileSize = engine->oclSampler->sobol.tileSize;
		const u_int overlapping = engine->oclSampler->sobol.overlapping;
		const u_int *subRegion = engine->GetFilm().GetSubRegion();
		const u_int subRegionWidth = subRegion[1] - subRegion[0] + 1;
		const u_int subRegionHeight = subRegion[3] - subRegion[2] + 1;
		const u_int tiletWidthCount = (subRegionWidth + tileSize - 1) / tileSize;
		const u_int tileHeightCount = (subRegionHeight + tileSize - 1) / tileSize;
		return overlapping * (tiletWidthCount * tileSize * tileHeightCount * tileSize + bucketSize - 1) / bucketSize;
	};

	while (!stop_token.stop_requested()) {
		//if (threadIndex == 0)
		//	SLG_LOG("[DEBUG] =================================");

		// Check if we are in pause mode
		if (engine->pauseMode) {
			// Check every 100ms if I have to continue the rendering
			while (!stop_token.stop_requested() && engine->pauseMode)
				std::this_thread::sleep_for(100ms);

			if (stop_token.stop_requested())
				break;
		}

		//------------------------------------------------------------------

		const double timeTransferStart = WallClockTime();

		// Transfer the film only if I have already spent enough time running
		// rendering kernels. This is very important when rendering very high
		// resolution images (for instance at 4961x3508)

		if (totalTransferTime < totalKernelTime * (1.0 / 100.0)) {
			// Async. transfer of the Film buffers
			threadFilms[0]->RecvFilm(intersectionDevice);

			// Async. transfer of GPU task statistics
			intersectionDevice.EnqueueReadBuffer(
				taskStatsBuff,
				CL_FALSE,
				sizeof(slg::ocl::pathoclbase::GPUTaskStats) * taskCount,
				gpuTaskStats.get());

			intersectionDevice.FinishQueue();

			// I need to update the film samples count

			double totalCount = 0.0;
			for (size_t i = 0; i < taskCount; ++i)
				totalCount += gpuTaskStats[i].sampleCount;
			threadFilms[0]->GetFilm().SetSampleCount(totalCount, totalCount, 0.0);

			//SLG_LOG("[DEBUG] film transferred");
		}
		const double timeTransferEnd = WallClockTime();
		totalTransferTime += timeTransferEnd - timeTransferStart;

		//------------------------------------------------------------------

		const double timeKernelStart = WallClockTime();

		// This is required for updating film denoiser parameter
		if (threadFilms[0]->GetFilm().GetDenoiser().IsEnabled()) {
			std::unique_lock<std::mutex> lock(engine->setKernelArgsMutex);
			SetAllAdvancePathsKernelArgs(0);
		}

		for (u_int i = 0; i < iterations; ++i) {
			// Trace rays
			intersectionDevice.EnqueueTraceRayBuffer(raysBuff, hitsBuff, taskCount);

			// Advance to next path state
			EnqueueAdvancePathsKernel();
		}
		totalIterations += iterations;

		intersectionDevice.FinishQueue();
		const double timeKernelEnd = WallClockTime();
		totalKernelTime += timeKernelEnd - timeKernelStart;

		/*if (threadIndex == 0)
			SLG_LOG("[DEBUG] transfer time: " << (timeTransferEnd - timeTransferStart) * 1000.0 << "ms "
					"kernel time: " << (timeKernelEnd - timeKernelStart) * 1000.0 << "ms "
					"iterations: " << iterations << " #"<< taskCount << ")");*/

		// Check if I have to adjust the number of kernel enqueued
		if (timeKernelEnd - timeKernelStart > targetTime)
			iterations = Max<u_int>(iterations - 1, 1);
		else
			iterations = Min<u_int>(iterations + 1, 128);

		// Check halt conditions
		if (engine->GetFilm().GetConvergence() == 1.f) {
			// With a bucketed sampler (Sobol), don't stop in the middle of a
			// bucket cycle: keep rendering until the shared bucket counter
			// completes the current cycle
			if (engine->oclSampler->type != slg::ocl::SOBOL || !samplerSharedDataBuff)
				break;
			if (!haltCyclePending) {
				sobolBucketCount = computeSobolBucketCount();
				haltCyclePass = readSobolBucketIndex() / sobolBucketCount;
				haltCyclePending = true;
			} else if (readSobolBucketIndex() / sobolBucketCount > haltCyclePass)
				break;
		}

		if (engine->photonGICache) {
                    if (engine->photonGICache->Update(threadIndex, engine->GetTotalEyeSPP(), pgicUpdateCallBack)) {
                            InitPhotonGI();
                            SetKernelArgs();
                    }
		}
	} // ~while

		//SLG_LOG("[PathOCLRenderThread::" << threadIndex << "] Rendering thread halted");
        if (stop_token.stop_requested())
		SLG_LOG("[PathOCLRenderThread::" << threadIndex << "] Rendering thread halted");

	threadFilms[0]->RecvFilm(intersectionDevice);
	intersectionDevice.FinishQueue();
	
	threadDone = true;

	// This is done to stop threads pending on barrier wait
	// inside engine->photonGICache->Update(). This can happen when an
	// halt condition is satisfied.
	if (engine->photonGICache)
		engine->photonGICache->FinishUpdate(threadIndex);
	
	intersectionDevice.PopThreadCurrentDevice();
	} catch (std::exception &e) {
		SLG_LOG("[PathOCLRenderThread::" << threadIndex << "] Rendering thread stopped on device error: " << e.what());
		try { intersectionDevice.PopThreadCurrentDevice(); } catch (...) {}
		threadDone = true;
	}
}

#endif
// vim: autoindent noexpandtab tabstop=4 shiftwidth=4

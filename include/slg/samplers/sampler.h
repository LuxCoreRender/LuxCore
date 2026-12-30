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

#ifndef _SLG_SAMPLER_H
#define	_SLG_SAMPLER_H

#include <string>
#include <vector>

#include "luxrays/core/randomgen.h"
#include "luxrays/usings.h"
#include "slg/slg.h"
#include "slg/film/film.h"
#include "slg/film/filmsamplesplatter.h"
#include "slg/film/sampleresult.h"

namespace slg {

//------------------------------------------------------------------------------
// OpenCL data types
//------------------------------------------------------------------------------

namespace ocl {
#include "slg/samplers/sampler_types.cl"
}

//------------------------------------------------------------------------------
// SamplerSharedData
//
// Used to share sampler specific data across multiple threads
//------------------------------------------------------------------------------

class SamplerSharedDataRegistry;

class SamplerSharedData {
public:
	SamplerSharedData() { }
	virtual ~SamplerSharedData() { }

	virtual void Reset() = 0;

	// Number of completed bucket cycles (bucketed samplers only: Sobol,
	// Random). Always 0 for non-bucketed samplers.
	virtual u_int GetPassCount(const u_int bucketCount) const { return 0; }

	static std::unique_ptr<SamplerSharedData> FromProperties(
		const luxrays::Properties &cfg,
		const luxrays::RandomGeneratorUPtr & rndGen,
		FilmPtr film
	);
};

//------------------------------------------------------------------------------
// Sampler
//------------------------------------------------------------------------------

typedef enum {
	RANDOM, METROPOLIS, SOBOL, RTPATHCPUSAMPLER, TILEPATHSAMPLER,
	SAMPLER_TYPE_COUNT
} SamplerType;

typedef enum {
	PIXEL_NORMALIZED_ONLY, SCREEN_NORMALIZED_ONLY,
	PIXEL_NORMALIZED_AND_SCREEN_NORMALIZED, ONLY_AOV_SAMPLE
} SampleType;

class Sampler : public luxrays::NamedObject {
public:
	Sampler(
		const luxrays::RandomGeneratorUPtr & rnd,
		FilmPtr flm,
		const FilmSampleSplatterUPtr& flmSplatter,
		const bool imgSamplesEnable
	) :
		NamedObject("sampler"),
		threadIndex(0),
		rndGen(rnd),
		film(flm),
		filmSplatter(flmSplatter),
		imageSamplesEnable(imgSamplesEnable)
	{}

	virtual ~Sampler() { }

	virtual void SetThreadIndex(const u_int index) { threadIndex = index; }

	virtual SamplerType GetType() const = 0;
	virtual std::string GetTag() const = 0;
	virtual void RequestSamples(const SampleType sampleType, const u_int size);

	// Number of pixel buckets for bucketed samplers (Sobol, Random),
	// 0 for non-bucketed samplers
	virtual u_int ComputeBucketCount() const { return 0; }

	// index 0 and 1 are always image X and image Y
	virtual float GetSample(const u_int index) = 0;
	virtual void NextSample(const std::vector<SampleResult> &sampleResults) = 0;

	// Transform the current object in Properties
	virtual luxrays::PropertiesUPtr ToProperties() const;

	//--------------------------------------------------------------------------
	// Static methods used by SamplerRegistry
	//--------------------------------------------------------------------------

	// Transform the current configuration Properties in a complete list of
	// object Properties (including all defaults values)
	static luxrays::PropertiesUPtr ToProperties(const luxrays::Properties &cfg);
	// Allocate a Object based on the cfg definition
	static SamplerUPtr FromProperties(
		const luxrays::Properties &cfg,
		const luxrays::RandomGeneratorUPtr & rndGen,
		FilmPtr film,
		const FilmSampleSplatterUPtr& flmSplatter,
		SamplerSharedDataSPtr sharedData
	);
	static slg::ocl::Sampler *FromPropertiesOCL(const luxrays::Properties &cfg);

	static void AddRequiredChannels(
		Film::FilmChannels &channels, const luxrays::Properties &cfg
	);

	static SamplerType String2SamplerType(const std::string &type);
	static std::string SamplerType2String(const SamplerType type);

	FilmRef GetFilm() { return *film; }
	FilmConstRef GetFilm() const { return *film; }

protected:
	static luxrays::PropertiesUPtr GetDefaultProps();


	void AtomicAddSampleToFilm(
		const SampleResult &sampleResult, const float weight = 1.f
	) const {
		if (sampleResult.useFilmSplat && filmSplatter)
			filmSplatter->AtomicSplatSample(GetFilm(), sampleResult, weight);
		else
			GetFilm().AtomicAddSample(
				sampleResult.pixelX, sampleResult.pixelY, sampleResult, weight
			);
	}

	void AtomicAddSamplesToFilm(
		const std::vector<SampleResult> &sampleResults, const float weight = 1.f
	) const {
		for (auto const &sr : sampleResults)
			AtomicAddSampleToFilm(sr, weight);
	}

	u_int threadIndex;
	const luxrays::RandomGeneratorUPtr & rndGen;
	FilmPtr film;
	const FilmSampleSplatterUPtr& filmSplatter;

	SampleType sampleType;
	u_int requestedSamples;
	// If samples 0 and 1 should be expressed in pixels
	bool imageSamplesEnable;
};

//------------------------------------------------------------------------------
// BucketCycleHalt
//
// Helper for render threads: decides when to stop on a halt condition. With
// a bucketed sampler (Sobol, Random), the first halt detection only records
// the current bucket cycle; the thread keeps rendering until the cycle
// completes, so the tail positions of the bucket currently being dealt are
// not left without their last sample (black-pixel grid when the halt lands
// one transfer early). Non-bucketed samplers stop immediately.
//------------------------------------------------------------------------------

class BucketCycleHalt {
public:
	// Returns true when the render thread should stop.
	// eyeSampleCount is the thread's count of traced eye (image) samples; pass
	// -1 when unknown. A thread that has not traced any eye sample since the
	// halt was first detected is not dealing image buckets, so there is no
	// bucket cycle of its to finish and it stops immediately (this is what
	// happens to PATHOCL native threads doing light tracing while the eye
	// sampler runs on a GPU: the host-side counter they watch never moves).
	bool Check(Film &film, const Sampler *eyeSampler,
		const SamplerSharedDataSPtr &sharedData, double eyeSampleCount = -1.0);

private:
	bool pending = false;
	u_int pass = 0;
	u_int bucketCount = 0;
	double eyeSamplesAtPending = -1.0;
};

}

#endif	/* _SLG_SAMPLER_H */
// vim: autoindent noexpandtab tabstop=4 shiftwidth=4

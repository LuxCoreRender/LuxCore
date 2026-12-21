/***************************************************************************
 * Copyright 1998-2026 by authors (see AUTHORS.txt)
 *
 *   This file is part of LuxCoreRender.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 ***************************************************************************/

#ifndef _LUXRAYS_KERNELPATH_H
#define	_LUXRAYS_KERNELPATH_H

#include <string>

#include "luxrays/core/device.h"

namespace luxrays {

// The GPU kernel delivery paths, in priority order (see docs/KERNELS.md)
enum class KernelPath {
	CUDA_RUNTIME = 1,	// path 1: compile at run time with the CUDA toolkit
	OPENCL_SOURCE		// path 2: compile from source at run time
};

// Test the delivery paths sequentially in the priority order CUDA > OpenCL
// for a kernel and return the first that fits:
// - CUDA_RUNTIME: a CUDA device is among the given devices (the kernel is
//   compiled at run time)
// - OPENCL_SOURCE: an OpenCL device is among the given devices (compile from
//   source at run time)
KernelPath SelectKernelPath(const DeviceDescriptions &devices);

std::string KernelPathToString(const KernelPath path);

}

#endif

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

#include "luxrays/kernels/kernelpath.h"

using namespace luxrays;

KernelPath luxrays::SelectKernelPath(const DeviceDescriptions &devices) {
	// 1. CUDA: run-time compilation
	for (const auto &desc : devices)
		if (desc.get().GetType() & DEVICE_TYPE_CUDA_ALL)
			return KernelPath::CUDA_RUNTIME;

	// 2. OpenCL: compile from source at run time
	for (const auto &desc : devices)
		if (desc.get().GetType() & DEVICE_TYPE_OPENCL_ALL)
			return KernelPath::OPENCL_SOURCE;

	return KernelPath::OPENCL_SOURCE;
}

std::string luxrays::KernelPathToString(const KernelPath path) {
	switch (path) {
		case KernelPath::CUDA_RUNTIME:
			return "CUDA (run-time compilation)";
		case KernelPath::OPENCL_SOURCE:
			return "OpenCL (source compilation)";
	}
	return "unknown";
}

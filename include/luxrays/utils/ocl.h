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

#ifndef _LUXRAYS_OPENCL_H
#define	_LUXRAYS_OPENCL_H

#if !defined(LUXRAYS_DISABLE_OPENCL)

// Khronos OpenCL headers (CL_TARGET_OPENCL_VERSION is set to 120 by the build
// system); headers and ICD loader come from the conan packages
// (see find_package(OpenCLHeaders)/find_package(OpenCLICDLoader)).
// opencl.h (not just cl.h) is needed for the cl_ext.h extension entry points,
// e.g. the clCreateProgramWithILKHR_fn typedef of cl_khr_il_program.
#include <CL/opencl.h>

#endif

#endif	/* _LUXRAYS_OPENCL_H */
// vim: autoindent noexpandtab tabstop=4 shiftwidth=4

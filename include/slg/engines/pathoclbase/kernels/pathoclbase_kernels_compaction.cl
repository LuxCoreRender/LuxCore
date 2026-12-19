#line 2 "pathoclbase_kernels_compaction.cl"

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

//------------------------------------------------------------------------------
// Path compaction (CUDA only, see pathocl.compaction.mask)
//
// The tasks of one warp are usually in different states, so many threads of a
// micro-kernel are idle. AdvancePaths_COMPACT writes the indices of the tasks in
// the requested state at the start of activeTasks. While the list is enabled,
// get_global_id(0) returns the index of a listed task and the threads beyond the
// end of the list exit at once (RETURN_IF_NOT_LISTED). Tasks are never moved.
//
// This file is compiled only when the compaction is enabled. The work group size
// on CUDA devices is 32, i.e. one warp.
//------------------------------------------------------------------------------

__kernel void AdvancePaths_COMPACT(
		__global GPUTaskState *tasksState,
		__global uint *activeTasks,
		const uint state
		) {
	// Not get_global_id(0): the first thread enables the list here
	const uint index = blockIdx.x * blockDim.x + threadIdx.x;
	if (index == 0)
		slgActiveTasks = activeTasks;

	const uint lane = threadIdx.x & 31u;
	const bool isActive = (tasksState[index].state == state);
	const uint activeLanes = __ballot_sync(0xffffffffu, isActive);
	if (!activeLanes)
		return;

	// One atomic operation per warp
	uint offset = 0;
	if (lane == 0)
		offset = atomicAdd(&slgActiveTaskCount, __popc(activeLanes));
	offset = __shfl_sync(0xffffffffu, offset, 0);

	if (isActive)
		activeTasks[offset + __popc(activeLanes & ((1u << lane) - 1u))] = index;
}

__kernel void AdvancePaths_COMPACT_END() {
	if (blockIdx.x * blockDim.x + threadIdx.x == 0) {
		slgActiveTasks = 0;
		slgActiveTaskCount = 0;
	}
}

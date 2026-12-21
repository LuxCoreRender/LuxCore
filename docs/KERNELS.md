# GPU kernels: delivery paths

LuxCore render kernels (PATHOCL, TILEPATHOCL, RTPATHOCL) can be delivered to
the GPU through two paths.

## The two paths, in priority order

| # | Path | How the kernel binary is obtained | Run-time compiling? |
|---|------|------------------------------------|---------------------|
| 1 | **CUDA** | compiled at run time by the CUDA toolkit (`CUDADevice::CompileProgram`) | yes |
| 2 | **OpenCL** | compiled at run time from source by the OpenCL driver; the compiled program is kept in the persistent kernel cache (`~/.config/luxcorerender.org/ocl_kernel_cache`) so subsequent runs reuse it | yes (first run only, then cached) |

**Default selection** (no orientation in the settings): for each kernel, the
paths are tested sequentially in the order above and the **first that fits**
is kept (`luxrays::SelectKernelPath`, `include/luxrays/kernels/kernelpath.h`):

- path 1 fits if a CUDA device is selected;
- path 2 fits if an OpenCL device is selected.

The selected path is logged per kernel, e.g.:

```
[PathOCLBaseOCLRenderThread::0] Kernel delivery path: OpenCL (compiled from source)
```

## Kernel properties relevant to all paths

- **fp32 only**: the kernels never use the `double` type; unsuffixed decimal
  literals are single precision (sources use `f` suffixes; OpenCL sources are
  compiled with `-cl-single-precision-constant`). Therefore the compiled
  programs carry no `Float64` capability and also run on no-fp64 devices
  (e.g. Intel iGPUs).
- **Device memory**: a device must hold the film + per-task + scene buffers.
  The capacity is tested against the driver-reported limits
  (`CL_DEVICE_GLOBAL_MEM_SIZE`, `CL_DEVICE_MAX_MEM_ALLOC_SIZE`) at selection
  and allocation time; a device that can't fit is skipped with a clear log
  line, and a `CL_OUT_OF_RESOURCES` at kernel launch stops only that device's
  render thread instead of aborting the process.

## OpenCL compilation is sequential

OpenCL kernel programs are always compiled **one at a time**
(`oclKernelPersistentCache::CompileMultiple`, and the `-k` cache fill loops
over the render engines sequentially too). Some drivers — e.g. Intel IGC —
abort the whole process when several large programs are built concurrently
(they fail gracefully with a build error when built alone), so no
parallelization of driver builds is attempted on the OpenCL path. (The CUDA
path keeps its own parallel compilation.) The split-kernel feature
(`opencl.splitkernels.enable`) is still useful on OpenCL: it keeps each
program small, which host-compiler drivers (AMD, Intel) handle more
reliably than the monolithic source.

## OpenCL host API

LuxCore targets the OpenCL 1.2 host API (`CL_TARGET_OPENCL_VERSION=120`) and
uses Khronos **OpenCL-Headers + OpenCL-ICD-Loader** (provided by LuxCoreDeps)
instead of a vendored loader: vendor drivers are picked up through the ICD
mechanism (`/etc/OpenCL/vendors/*.icd` on Linux, the registry on Windows).

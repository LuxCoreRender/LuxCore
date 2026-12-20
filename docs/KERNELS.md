# GPU kernels: delivery paths and pre-compilation

LuxCore render kernels (PATHOCL, TILEPATHOCL, RTPATHOCL) can be delivered to
the GPU through three paths. See `SPIRV_PRECOMPILATION.md` for the practical
bake/build guide.

## The three paths, in priority order

| # | Path | How the kernel binary is obtained | Run-time compiling? |
|---|------|------------------------------------|---------------------|
| 1 | **CUDA** | compiled at run time by the CUDA toolkit (`CUDADevice::CompileProgram`) | yes |
| 2 | **Vulkan** | precompiled SPIR-V, **"vulkan" flavour** (clspv, from LuxCoreBuildTools), embedded in the binary and loaded through the Vulkan API | no |
| 3 | **OpenCL** | precompiled SPIR-V, **"opencl" flavour** (clang), embedded and ingested via `cl_khr_il_program`; if no module matches, the persistent kernel cache; if still nothing, source compilation | only as fallback |

**Default selection** (no orientation in the settings): for each kernel, the
paths are tested sequentially in the order above and the **first that fits**
is kept (`luxrays::SelectKernelPath`, `include/luxrays/kernels/kernelpath.h`):

- path 1 fits if a CUDA device is selected;
- path 2 fits if the Vulkan path is enabled (`LUXRAYS_ENABLE_VULKAN=ON`,
  feature flag — **OFF by default** for now), a Vulkan device is present and
  the baked "vulkan" module exists for the kernel hash;
- path 3 fits if an OpenCL device is selected; within it, the baked "opencl"
  module is used when present, otherwise the source is compiled.

The selected path is logged per kernel, e.g.:

```
[PathOCLBaseOCLRenderThread::0] Kernel delivery path: OpenCL (precompiled SPIR-V, opencl flavour)
```

## SPIR-V flavours

Both precompiled flavours are produced at **build time**, in CMake, by the
`spirv-bake` target (`build-system/spirv` standalone project, and the in-tree
bake in `src/slg/CMakeLists.txt`):

| Flavour | Compiler | Consumed by | Notes |
|---------|----------|-------------|-------|
| `vulkan` | clspv (LuxCoreBuildTools, on PATH after `make deps`) | Vulkan (path 2) | SPIR-V for the Vulkan environment; baked only with `LUXRAYS_ENABLE_VULKAN=ON` |
| `opencl` | clang (external resource for now, `find_program`) | OpenCL via `cl_khr_il_program` (path 3) | emits the `OpenCL.std` extended instruction set, which some IL loaders (e.g. Intel's) require — clspv emits `GLSL.std.450`, rejected by them |

Each flavour is baked per variant (`<engine>_<vendor>_<flavour>`, e.g.
`pathocl_nvidia_opencl`), with the exact run-time parameters (including
`-D LUXRAYS_SPIRV_FLAVOUR_<FLAVOUR>`, which is part of the kernel cache hash
and distinguishes the flavours in the embedded registry). All baked modules
are optimized with **spirv-opt -O** when available.

The bake pipeline per (variant, flavour):

```
spirv-baker  -->  <variant>_<flavour>.cl + .params + spirvmanifest.txt
CompileSPIRV.cmake (clspv or clang)  -->  <variant>_<flavour>.spv
spirv-opt -O  -->  optimized module
GenerateEmbeddedSPIRV.cmake  -->  embeddedspirv.cpp registry (hash --> module)
```

At run time the OpenCL side looks the module up by the kernel cache hash
(`GetEmbeddedSPIRVModule`, `include/luxrays/utils/embeddedspirv.h`) and falls
back to the persistent cache (`~/.config/luxcorerender.org/ocl_kernel_cache`)
and then to source compilation. `LUXRAYS_SPIRV_BAKED_DIR` can point the main
build at a bake produced elsewhere (this is what the CI does).

## Kernel properties relevant to all paths

- **fp32 only**: the kernels never use the `double` type; unsuffixed decimal
  literals are single precision (sources use `f` suffixes; the bakers are
  invoked with `--cl-single-precision-constant` / `-cl-single-precision-constant`).
  Therefore the baked modules carry no `Float64` capability and also load on
  no-fp64 devices (e.g. Intel iGPUs). Note that the Intel OpenCL driver
  additionally requires the `OpenCL.std` builtin set, hence the clang-based
  "opencl" flavour.
- **Device memory**: a device must hold the film + per-task + scene buffers.
  The capacity is tested against the driver-reported limits
  (`CL_DEVICE_GLOBAL_MEM_SIZE`, `CL_DEVICE_MAX_MEM_ALLOC_SIZE`) at selection
  and allocation time; a device that can't fit is skipped with a clear log
  line, and a `CL_OUT_OF_RESOURCES` at kernel launch stops only that device's
  render thread instead of aborting the process.
- **RTPATHOCL bake suspension**: `LUXRAYS_SPIRV_SKIP_RTPATHOCL` (default ON)
  skips the rtpathocl bake variants (abnormally slow compilation);
  re-enable with `-DLUXRAYS_SPIRV_SKIP_RTPATHOCL=OFF`.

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

## SPIR-V ingestion support detection

A device is considered able to ingest the embedded pre-compiled SPIR-V
modules if it advertises the `cl_khr_il_program` extension
(`SupportsSPIRVIngestion`). LuxCore targets the OpenCL 1.2 host API
(`CL_TARGET_OPENCL_VERSION=120`), so the core `clCreateProgramWithIL`
(OpenCL 2.1+) is not declared; the `cl_khr_il_program` extension entry point
`clCreateProgramWithILKHR` is resolved at runtime with
`clGetExtensionFunctionAddressForPlatform` (the ICD loader does not export it
as a plain symbol). LuxCore uses Khronos **OpenCL-Headers + OpenCL-ICD-Loader**
(provided by LuxCoreDeps) instead of the old vendored clew runtime loader.

Advertising the extension does not guarantee that the driver can *build* the
module: some drivers (e.g. Intel IGC on the large LuxCore modules) terminate
the process with a fatal signal instead of returning a build error. The IL
ingestion (`clCreateProgramWithILKHR` + `clBuildProgram` in
`CompileFromEmbeddedSPIRV`, `src/luxrays/utils/ocl.cpp`) is therefore guarded
by a scoped SIGABRT/SIGSEGV handler: on a fatal signal it logs a WARNING,
marks the device (`MarkSPIRVIngestionError`) so the IL ingestion is not
retried on it during the session, and falls back to source compilation.
Signals raised outside the guarded section keep their default behavior.

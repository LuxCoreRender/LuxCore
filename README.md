### LuxCoreRender

![LuxCoreRender alt text](https://luxcorerender.org/wp-content/uploads/2017/12/wallpaper_lux_05_rend1b.jpg)

LuxCoreRender is a physically correct, unbiased rendering engine. It is built on
physically based equations that model the transportation of light. This allows
it to accurately capture a wide range of phenomena which most other rendering
programs are simply unable to reproduce.

You can find more information about at https://www.luxcorerender.org


### Building

#### Build documentation
Complete build documentation can be found in the wiki: https://wiki.luxcorerender.org/Building_LuxCoreRender.

Here is a short extract, please refer to link above for more information.


#### Tool requirements
[Mandatory] First, ensure you have a suitable toolchain:
- Windows: MSVC >= 194x _latest version_
- Linux: gcc 14
- MacOS Arm: XCode 15.4

[Mandatory] Then, ensure the following software is also installed and available in
the PATH:
- Git
- Python 3
- Conan (`pip install conan`)
- CMake
- patchelf (for Linux and MacOS)

[Optional, but recommended] In addition, you may install the following
software:
- [Github CLI](https://cli.github.com/) (for dependency signature checking)
- [repairwheel](https://pypi.org/project/repairwheel/) (to build test wheels)
- [nektos/act](https://github.com/nektos/act) (to test Github scripts locally)
- [Doxygen](https://www.doxygen.nl/download.html) (to generate development documentation)

[Mandatory, Windows only] For Windows, ensure the command line is configured
for building (`vcvarsall.bat`).


#### Quick build

```
git clone https://github.com/LuxCoreRender/LuxCore.git

cd LuxCore
git checkout for_v2.10

make deps
make
```

This will download LuxCore source code and LuxCore precompiled dependencies,
configure CMake and start the build.

Nota: second `make` statement can also name a specific target. Examples:
`make luxcore` `make pyluxcore` `make luxcoreconsole` `make luxcoreui`

#### Portable build (`x86-64-v2`, Linux x86_64)

By default dependencies and samples are built with `-march=x86-64-v3`
(AVX2/FMA/BMI; Haswell, 2013 and newer). For older CPUs that do not support
these instructions (for example Intel Ivy Bridge / Xeon E3-1280 V2), use the
`portable` variant:

```
export LUX_CPU_VARIANT=portable
make deps
make luxcore luxcoreui luxcoreconsole
```

On Linux, the variable must be exported (plain assignment is not enough).
`LUX_CPU_VARIANT` accepts `v3` (default; unset or empty also means `v3`) or
`portable`; any other value is an error.

The `portable` variant downloads `luxcore-deps-ubuntu-latest-portable.zip`
from the LuxCoreDeps release, builds dependencies and LuxCore with
`-march=x86-64-v2` (SSE4.2/POPCNT, without AVX/AVX2/BMI/FMA) and OpenVDB with
`simd=SSE42`, and produces `LuxCore-Samples-Linux-X64-portable.zip`. The
regular assets (`luxcore-deps-ubuntu-latest.zip`,
`LuxCore-Samples-Linux-X64.zip`) remain `x86-64-v3` and unchanged.

Portable is supported on Linux x86_64 only; requesting it on other platforms
is an error. Because portable builds do not use AVX2/FMA/BMI instructions,
they are slower on modern CPUs; this is an intentional trade-off for
compatibility. Do not mix variants in the same `out/` directory: `make deps`
refuses to reuse an `out/` prepared for another variant, run `make clear`
before switching. Python wheels are not affected by `LUX_CPU_VARIANT` and
keep their current baseline.

#### Build type

Build type can be controlled by environment variable `LUX_BUILD_TYPE`.
Available build types are `Release` and `Debug` (case sensitive). Default is
`Release`.

#### Other commands

- `make clean`: clean build tree (delete intermediate files)
- `make clear`: remove build tree
- `make config`: configure/reconfigure project
- `make deps`: update dependencies
- `make doc`: build Doxygen documentation



### LuxCore library

LuxCore is the new LuxCoreRender v2.x C++ and Python API. It is released under
Apache Public License v2.0 and can be freely used in open source and commercial
applications.

You can find more information about the API at
https://wiki.luxcorerender.org/LuxCore_API

### LuxCoreUI

This is the most complete example of LuxCore API usage and it is available in
the [`samples/luxcoreui`](samples/luxcoreui) directory.

To see how it works, just run `luxcoreui` from the root directory:

Linux/MacOS:
```
./out/install/Release/bin/luxcoreui scenes/cornell/cornell.cfg
```

Windows:
```
out\install\Release\bin\luxcoreui scenes\cornell\cornell.cfg
```

(assuming you selected Release as a build type)

### LuxCoreConsole

This is a simple example of a command line renderer written using LuxCore API
and it is available in the [`samples/luxcoreconsole`](samples/luxcoreconsole)
directory.
Just run `luxcoreconsole` from the root directory with:

Linux/MacOS:
```
./out/install/Release/bin/luxcoreconsole -D batch.halttime 10 scenes/cornell/cornell.cfg
```

Windows:
```
out\install\Release\bin\luxcoreconsole -D batch.halttime 10 scenes\cornell\cornell.cfg
```

(assuming you selected Release as a build type)
### Authors

See AUTHORS.txt file.

### Credits

A special thanks goes to:

- Alain "Chiaroscuro" Ducharme for Blender 2.5 exporter and several scenes provided;
- Sladjan "lom" Ristic for several scenes provided;
- Riku "rikb" Walve for source patches;
- David "livuxman" Rodriguez for source patches;
- [Daniel "ZanQdo" Salazar](http://www.3developer.com) for Sala scene and Michael "neo2068" Klemm for SLG2 adaptation;
- [Mourelas Konstantinos "Moure"](http://moure-portfolio.blogspot.com) for Room Scene;
- Diego Nehab for PLY reading/writing library;
- [HDR Labs sIBL archive](http://www.hdrlabs.com/sibl/archive.html) and
  [SHT Lab](http://shtlab.blogspot.com/2009/08/hdri-panoramic-skies-for-free.html) for HDR maps;
- [Chronosphere](http://chronosphere.home.comcast.net/~chronosphere/radiosity.htm) for Cornell Blender scene;
- [libPNG](http://www.libpng.org) authors;
- [zlib](http://www.zlib.net) authors;
- [OpenEXR](http://www.openexr.com) authors;
- [OpenImageIO](http://www.openimageio.org) authors;
- [Tomas Davidovic](http://www.davidovic.cz) for [SmallVCM](http://www.smallvcm.com), an endless source of hints;
- [GLFW](http://www.glfw.org) authors;
- [ImGUI](https://github.com/ocornut/imgui) authors;
- [Cycles](https://www.blender.org) authors for HSV/RGB conversion code;
- [OpenVDB](http://www.openvdb.org) authors;
- [Eigen](http://eigen.tuxfamily.org) authors;
- Yangli Hector Yee, Steven Myint and Jeff Terrace for [perceptualdiff](https://github.com/myint/perceptualdiff);
- Michael Labbe for [Native File Dialog](https://github.com/mlabbe/nativefiledialog);
- Sven Forstmann's [quadric mesh simplification code](https://github.com/sp4cerat/Fast-Quadric-Mesh-Simplification).
- [SpdLog](https://github.com/gabime/spdlog) authors

### License

This software is released under Apache License Version 2.0 (see COPYING.txt file).

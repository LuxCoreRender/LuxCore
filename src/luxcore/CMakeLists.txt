################################################################################
# Copyright 1998-2026 by authors (see AUTHORS.txt)
#
#   This file is part of LuxCoreRender.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
################################################################################

################################################################################
################################################################################
################################################################################
###
### LuxCore Library
###
################################################################################
################################################################################
################################################################################

# Configure a header file to pass some of the CMake settings
# to the source code:

set(generated_header_dir "${GENERATED_INCLUDE_DIR}/luxcore")

file(MAKE_DIRECTORY ${generated_header_dir})

configure_file(
  "${PROJECT_SOURCE_DIR}/include/luxcore/cfg.h.in"
  "${generated_header_dir}/cfg.h"
)

add_subdirectory(luxparser)

################################################################################
#
# LuxCore Docs
#
################################################################################


include(doxylux)
generate_doc(luxcore)


################################################################################
#
# LuxCore library
#
################################################################################

set(LUXCORE_SRC
  ${PROJECT_SOURCE_DIR}/src/luxcore/luxcore.cpp
  ${PROJECT_SOURCE_DIR}/src/luxcore/luxcoreimpl.cpp
  ${PROJECT_SOURCE_DIR}/src/luxcore/luxcoreinit.cpp
  ${PROJECT_SOURCE_DIR}/src/luxcore/kernelcachefill.cpp
)
SOURCE_GROUP("Source Files\\LuxCore Library" FILES ${LUXCORE_SRCS})

SOURCE_GROUP(
    "Source Files\\LuxCore Library\\Generated"
    FILES
    ${generated_parser_dir}/luxparse.cpp
    ${generated_parser_dir}/luxlex.cpp
)

include_directories(${PROJECT_SOURCE_DIR}/deps/bcd-1.1/include)

add_library(luxcore SHARED ${LUXCORE_SRC} "${generated_header_dir}/cfg.h")
add_library(luxcore_static STATIC ${LUXCORE_SRC} "${generated_header_dir}/cfg.h")

target_link_libraries(luxcore PRIVATE
    onetbb::onetbb
    oidn::oidn
    # See the KERNEL_ARCHIVES_LINK definition in the main CMakeLists.txt
    ${KERNEL_ARCHIVES_LINK}
    bcd
    robin_hood::robin_hood
    boost::boost
    spdlog::spdlog_header_only
    fmt::fmt
    openjph::openjph
    openimageio::openimageio
    openjp2
    embree::embree
    luxparser
)

if(NOT LUXRAYS_DISABLE_OPENCL)
  # luxcoreimpl.h pulls slg/luxrays headers that include CL/cl.h
  target_link_libraries(luxcore PRIVATE OpenCL::OpenCL ${CMAKE_DL_LIBS} Threads::Threads)
endif()
target_link_libraries(luxcore_static PRIVATE
    # See the KERNEL_ARCHIVES_LINK definition in the main CMakeLists.txt
    ${KERNEL_ARCHIVES_LINK}
    bcd
    robin_hood::robin_hood
    boost::boost
    spdlog::spdlog_header_only
    fmt::fmt
    openjph::openjph
    openimageio::openimageio
    embree::embree
    luxparser
)

if(NOT LUXRAYS_DISABLE_OPENCL)
  target_link_libraries(luxcore_static PRIVATE OpenCL::OpenCL ${CMAKE_DL_LIBS} Threads::Threads)
endif()

add_definitions(-DCPP_API_EXPORTS ${VISIBILITY_FLAGS}) # for controlling visibility
link_directories (${SLG_LIB_DIR} ${LuxRays_LIB_DIR})

set_target_properties(luxcore PROPERTIES WINDOWS_EXPORT_ALL_SYMBOLS ON)
set_target_properties(luxcore_static PROPERTIES WINDOWS_EXPORT_ALL_SYMBOLS ON)

message(status ${INSTALL_EXCLUDE_REGEXES})
install(
    TARGETS luxcore
    RUNTIME_DEPENDENCIES
    PRE_EXCLUDE_REGEXES "api-ms-" "ext-ms-" "clang_rt"
    POST_EXCLUDE_REGEXES ${INSTALL_EXCLUDE_REGEXES}
    DIRECTORIES ${CONAN_RUNTIME_LIB_DIRS}
    COMPONENT luxcore
    FRAMEWORK
      DESTINATION luxcore
    OPTIONAL
    PERMISSIONS
      OWNER_WRITE OWNER_READ OWNER_EXECUTE
      GROUP_READ GROUP_EXECUTE
      WORLD_READ WORLD_EXECUTE
)

# Windows: install asan, if required
IF(DEFINED ENV{LUX_SANITIZE} AND MSVC)
    include(ImplibUtils)
    find_library(ASAN_IMPLIB "clang_rt.asan_dynamic-x86_64")
    implib_to_dll(ASAN_IMPLIB)
    #set(CMAKE_LIBRARY_PATH "${CMAKE_LIBRARY_PATH};${ASAN_LIBRARY_PATH}")
    add_library(ASAN SHARED IMPORTED)
    set_target_properties(ASAN PROPERTIES
        IMPORTED_LOCATION ${ASAN_LIBRARY}
        IMPORTED_IMPLIB ${ASAN_IMPLIB}
    )
    cmake_path(GET ASAN_LIBRARY STEM LAST_ONLY ASAN_STEM)
    cmake_path(GET ASAN_LIBRARY PARENT_PATH ASAN_PATH)
    cmake_path(APPEND ASAN_PDB "${ASAN_PATH}" "${ASAN_STEM}.pdb")
    MESSAGE(STATUS "Installing ${ASAN_LIBRARY} ${ASAN_STEM}.pdb")
    install(
        FILES "${ASAN_LIBRARY}" "${ASAN_PDB}"
        COMPONENT luxcore
        DESTINATION bin
    )
    #install(
        #FILES "$<TARGET_PDB_FILE:ASAN>"
        #COMPONENT luxcore
        #DESTINATION bin
    #)
ENDIF()

# Windows: Install pdb file (if msvc and debug)
if(MSVC)
  install(FILES "$<$<CONFIG:Debug>:$<TARGET_PDB_FILE:luxcore>>"
    COMPONENT luxcore
    DESTINATION bin
    OPTIONAL
  )
endif()

# Install oidn_denoise_cpu
if(WIN32)
    install(
        PROGRAMS "${LUX_OIDN_DEVICE_CPU}"
        TYPE BIN
        COMPONENT luxcore
    )
endif()
if(LINUX)
    install(
        PROGRAMS "${LUX_OIDN_DEVICE_CPU}"
        TYPE LIB
        COMPONENT luxcore
        PERMISSIONS
          OWNER_WRITE OWNER_READ OWNER_EXECUTE
          GROUP_READ GROUP_EXECUTE
          WORLD_READ WORLD_EXECUTE
    )
    ## This step seems necessary for some distros (including Ubuntu...)
    #install(
      #PROGRAMS "${LUX_OIDN_CORE}"
        #TYPE LIB
        #COMPONENT luxcore
        #PERMISSIONS
          #OWNER_WRITE OWNER_READ OWNER_EXECUTE
          #GROUP_READ GROUP_EXECUTE
          #WORLD_READ WORLD_EXECUTE
    #)
endif()
# For MacOS, DENOISE_CPU is declared as dep and directly installed by
# luxcore's runtime_dependencies

# Install nvrtc
if(WIN32)
  set(LUX_NVRTC_LIST "${LUX_NVRTC}")
  message(STATUS "NVRTC installation: ${LUX_NVRTC_LIST}")
  install(
      PROGRAMS ${LUX_NVRTC_LIST}
      TYPE BIN
      COMPONENT luxcore
      PERMISSIONS
        OWNER_WRITE OWNER_READ OWNER_EXECUTE
        GROUP_READ GROUP_EXECUTE
        WORLD_READ WORLD_EXECUTE
  )
endif()
if(LINUX)
  set(LUX_NVRTC_LIST "${LUX_NVRTC}")
  install(
      PROGRAMS ${LUX_NVRTC_LIST}
      TYPE LIB
      COMPONENT luxcore
      PERMISSIONS
        OWNER_WRITE OWNER_READ OWNER_EXECUTE
        GROUP_READ GROUP_EXECUTE
        WORLD_READ WORLD_EXECUTE
  )
endif()
# No nvrtc for MacOS (no Nvidia card?)



################################################################################
#
# Predefines
#
################################################################################

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "../lib")

# SPDX-FileCopyrightText: 2025 Authors (see AUTHORS.txt)
#
# SPDX-License-Identifier: Apache-2.0

"""Make wheel command."""

import sys
import json
import subprocess
import tempfile
import shutil
import platform
import os
import shlex
import itertools
import re
import sysconfig
import logging
import sys
import runpy
from pathlib import Path
from string import Template

from .constants import PARAMS
from .utils import logger, pack, fail, Colors, get_dep_version, run_module
from .build import build_and_install
from .config import config
from .windows import win_recompose

# Following snippets are intended to wheel reconstruction
_WHEEL_SNIPPET = """\
Wheel-Version: 1.0
Generator: fake 0.0.0
Root-Is-Purelib: false
Tag: {}
"""

_METADATA_SNIPPET = """\
Metadata-Version: 2.2
Name: pyluxcore
Version: {}
Summary: LuxCore Python bindings
Keywords: raytracing,ray tracing,rendering,pbr,physical based rendering,path tracing
Author: LuxCoreRender
Requires-Python: >=3.10
Requires-Dist: {}; sys_platform != "darwin"
"""

_ENTRYPOINTS_SNIPPET = """\
[console_scripts]
pyluxcoretest = pyluxcoretest:main
pyluxcore-console = pyluxcoretools.console.cmd:main
pyluxcore-maketx = pyluxcoretools.maketx.cmd:main
pyluxcore-merge = pyluxcoretools.merge.cmd:main
pyluxcore-netmenu = pyluxcoretools.netmenu.cmd:main
pyluxcore-netconsole = pyluxcoretools.netconsole.cmd:main
pyluxcore-netnode = pyluxcoretools.netnode.cmd:main

[gui_scripts]
pyluxcore-netconsole-ui = pyluxcoretools.netconsole.ui:main
pyluxcore-netnode-ui = pyluxcoretools.netnode.ui:main
"""


def _compute_platform_tag():
    """Compute tag.

    This tag may not be totally correct. Do not use in production.
    https://packaging.python.org/en/latest/specifications/platform-compatibility-tags
    """
    system, machine = platform.system(), platform.machine()
    if system == "Linux":
        return "linux_x86_64"
    if system == "Windows":
        if machine.lower() == "arm64":
            return "win_arm64"
        return "win_amd64"
    if system == "Darwin" and machine == "arm64":
        return "macosx_14_2"

    # Failed:
    return fail("Unknown platform/system: '%s' / '%s'", platform, machine)


def _get_lib_paths():
    """Get library paths for dependencies."""
    base = PARAMS.BINARY_DIR / "dependencies" / "full_deploy" / "host"
    paths_bin = (str(p.absolute()) for p in base.rglob("**/bin"))
    paths_lib = (str(p.absolute()) for p in base.rglob("**/lib"))
    paths = itertools.chain(paths_bin, paths_lib)
    result = [["-l", Path(p)] for p in paths]
    result = list(itertools.chain.from_iterable(result))
    return result


def _check_repairwheel():
    output = run_module("repairwheel", ["-V"])
    logger.info("repairwheel version: %s", output)
    version = output.split(".")
    if version < ["0", "7", "0"]:
        fail("repairwheel >= 0.7.0 is required")


def make_wheel(args):
    """Build a wheel."""
    # Check repairwheel
    _check_repairwheel()

    # Set default build type to debug
    PARAMS.DEFAULT_BUILD_TYPE = "Debug"

    # Build and install pyluxcore
    args.target = "pyluxcore"
    config(args)
    build_and_install(args)

    # Disclaim
    disclaimer = (
        f"{Colors.WARNING2}"
        "This command builds a TEST wheel, "
        "not fully compliant to standard "
        "and only intended for test. "
        f"{Colors.WARNING3}"
        "DO NOT USE IN PRODUCTION."
        f"{Colors.ENDC}"
    )
    logger.warning(disclaimer)

    # Compute version
    build_settings_file = Path("build-system", "build-settings.json")
    with open(build_settings_file, encoding="utf-8") as in_file:
        default_version = json.load(in_file)["DefaultVersion"]
    version = ".".join(default_version[i] for i in ("major", "minor", "patch"))

    # Compute tag
    vinfo = sys.version_info
    python_tag = f"cp{vinfo.major}{vinfo.minor}"
    abi_tag = python_tag
    platform_tag = _compute_platform_tag()
    tag = f"{python_tag}-{abi_tag}-{platform_tag}"

    logger.info("Making wheel for version '%s' and tag '%s'", version, tag)
    with (
        tempfile.TemporaryDirectory() as wheeltree,
        tempfile.TemporaryDirectory() as raw_wheel,
    ):
        # We create an install tree, with all the wheel components, then we
        # pack it into a raw wheel and eventually we repair it.
        #
        # Additionnally, on Windows, we recompose the wheel (restablishing
        # oidnDenoise.exe and OpenImageDenoise_device_cpu.dll)

        # Set destination folders
        wheeltree = Path(wheeltree)
        raw_wheel_dir = Path(raw_wheel)

        # Check Python version in extension
        extension_path = PARAMS.INSTALL_DIR / "pyluxcore"
        extensions = [
            f.name
            for f in extension_path.iterdir()
            if f.is_file()
            and f.name.startswith("pyluxcore")
            and f.suffix in (".pyd", ".so")
        ]
        for extension in extensions:
            break
        else:
            raise RuntimeError(f"No extension in {extension_path}")
        ext_version = None
        try:
            ext_version = re.search(r"\.[^.]*?(\d+)", extension).group(1)
        except AttributeError:
            logger.warning(
                f"{Colors.WARNING2}"
                "Could not get version tag from extension name "
                f"('{extension}'). "
                "Compatibility between extension tag and wheel tag could not "
                "be verified."
                f"{Colors.ENDC}"
            )

        soabi = sysconfig.get_config_var("SOABI")
        # SOABI is not defined on Windows: use the running interpreter version
        abi_version = (
            re.search(r"(\d+)", soabi).group(1)
            if soabi
            else f"{sys.version_info.major}{sys.version_info.minor}"
        )

        if ext_version is not None and ext_version != abi_version:
            raise RuntimeError(
                "Cannot build wheel: "
                f"Extension Python version ({ext_version}) is different "
                f"from Wheel Python version ({abi_version})."
            )

        # Create dist-info folder
        dist_info = wheeltree / f"pyluxcore-{version}.dist-info"
        dist_info.mkdir(exist_ok=True)

        # Export WHEEL file
        with open(dist_info / "WHEEL", "w", encoding="utf-8") as f:
            f.write(_WHEEL_SNIPPET.format(tag))

        # Export METADATA file
        with open(dist_info / "METADATA", "w", encoding="utf-8") as f:
            nvrtc_version = get_dep_version("nvrtc")
            logger.info("NVRTC version: %s", nvrtc_version)
            major = int(nvrtc_version.split(".")[0])
            requirement = (
                f"nvidia-cuda-nvrtc-cu{major}=={nvrtc_version}"
                if major <= 12
                else f"nvidia-cuda-nvrtc=={nvrtc_version}"
            )

            f.write(_METADATA_SNIPPET.format(version, requirement))

        # Export entry_points.txt file
        with open(dist_info / "entry_points.txt", "w", encoding="utf-8") as f:
            f.write(_ENTRYPOINTS_SNIPPET)

        # Copy subfolders into tree
        shutil.copytree(
            PARAMS.SOURCE_DIR / "python" / "pyluxcore",
            wheeltree / "pyluxcore",
            dirs_exist_ok=True,
        )
        shutil.copytree(
            PARAMS.SOURCE_DIR / "python" / "pyluxcoretest",
            wheeltree / "pyluxcoretest",
            dirs_exist_ok=True,
        )
        shutil.copytree(
            PARAMS.SOURCE_DIR / "python" / "pyluxcoretools",
            wheeltree / "pyluxcoretools",
            dirs_exist_ok=True,
        )
        shutil.copytree(
            PARAMS.INSTALL_DIR / "pyluxcore",
            wheeltree / "pyluxcore",
            dirs_exist_ok=True,
        )
        shutil.copytree(
            PARAMS.INSTALL_DIR / "pyluxcore.libs",
            wheeltree / "pyluxcore.libs",
            dirs_exist_ok=True,
        )

        # Pack wheel
        logger.info("Packing wheel")
        pack(wheeltree, raw_wheel)
        wheelname = f"pyluxcore-{version}-{tag}.whl"

        # Then repair
        wheel_lib_dir = PARAMS.INSTALL_DIR / "lib"
        logger.info("Repairing wheel")
        input_path = raw_wheel_dir / wheelname
        logging.basicConfig(level=logging.DEBUG)
        repair_args = [
            "-l",
            wheel_lib_dir,
            *_get_lib_paths(),
            "-o",
            PARAMS.WHEELHOUSE_DIR,
            input_path,
        ]
        run_module("repairwheel", repair_args)

        # And, for Windows, recompose
        if platform.system() == "Windows":
            args.wheel = PARAMS.WHEELHOUSE_DIR / wheelname
            win_recompose(args)

        # Finally, execute hook if exists
        if PARAMS.WHEEL_HOOK:
            # Substitute token(s)
            wheel_path = '\"' + str(args.wheel.absolute()) + '\"'
            python_path= '\"' + str(Path(shutil.which("python"))) + '\"'
            expanded_hook = Template(PARAMS.WHEEL_HOOK).substitute(
                WHEEL=wheel_path,
                PYTHON=python_path,
            )
            logger.debug("Executing hook: %s", expanded_hook)
            try:
                result = subprocess.check_output(
                    shlex.split(expanded_hook),
                    text=True,
                    cwd=os.getcwd()
                )
            except subprocess.CalledProcessError as err:
                fail(err)
            logger.info(result)

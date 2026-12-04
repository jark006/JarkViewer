"""Compile the frame-pacing invariants with MSVC; put all outputs in TEMP."""

import os
from pathlib import Path
import subprocess
import tempfile


def version(path):
    return tuple(int(part) for part in path.name.split("."))


def main():
    program_x86 = Path(os.environ["ProgramFiles(x86)"])
    vswhere = program_x86 / "Microsoft Visual Studio/Installer/vswhere.exe"
    installation = Path(subprocess.check_output([str(vswhere), "-latest", "-products", "*",
        "-requires", "Microsoft.VisualStudio.Component.VC.Tools.x86.x64", "-property", "installationPath"],
        text=True, encoding="utf-8").strip())
    msvc = max((installation / "VC/Tools/MSVC").iterdir(), key=version)
    sdk = program_x86 / "Windows Kits/10"
    sdk_version = max((sdk / "Include").glob("10.*"), key=version).name
    binary = msvc / "bin/Hostx64/x64"
    env = dict(os.environ, VSLANG="1033")
    env["PATH"] = str(binary) + os.pathsep + env.get("PATH", "")
    source = Path(__file__).with_suffix(".cpp")
    with tempfile.TemporaryDirectory(prefix="jv-frame-pacer-") as directory:
        output = Path(directory)
        subprocess.run([str(binary / "cl.exe"), "/nologo", "/utf-8", "/std:c++latest", "/EHsc", "/MT",
            "/I" + str(msvc / "include"), "/I" + str(sdk / "Include" / sdk_version / "ucrt"),
            str(source), "/Fo:" + str(output / "test.obj"), "/Fe:" + str(output / "test.exe"), "/link",
            "/LIBPATH:" + str(msvc / "lib/x64"),
            "/LIBPATH:" + str(sdk / "Lib" / sdk_version / "ucrt/x64"),
            "/LIBPATH:" + str(sdk / "Lib" / sdk_version / "um/x64")], check=True, env=env)
        subprocess.run([str(output / "test.exe")], check=True)


if __name__ == "__main__":
    main()

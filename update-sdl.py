#!/usr/bin/env python3
"""Replace the vendored SDL headers, import library, DLL and license with those of an SDL release.

Usage: update-sdl.py VERSION
VERSION is an SDL release such as 3.4.22.
"""

import shutil
import sys
import tempfile
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parent


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    version = sys.argv[1]
    url = f"https://github.com/libsdl-org/SDL/releases/download/release-{version}/SDL3-devel-{version}-VC.zip"
    with tempfile.TemporaryDirectory() as temp:
        archive, _ = urllib.request.urlretrieve(url, Path(temp) / "SDL3.zip")
        shutil.unpack_archive(archive, temp)
        sdl = Path(temp) / f"SDL3-{version}"
        shutil.rmtree(ROOT / "external/SDL3/include", ignore_errors=True)
        shutil.copytree(sdl / "include", ROOT / "external/SDL3/include")
        shutil.copyfile(sdl / "lib/x86/SDL3.lib", ROOT / "external/SDL3/lib/x86/SDL3.lib")
        shutil.copyfile(sdl / "lib/x86/SDL3.dll", ROOT / "data/SDL3.dll")
        shutil.copyfile(sdl / "LICENSE.txt", ROOT / "external/SDL3/LICENSE.txt")


if __name__ == "__main__":
    main()

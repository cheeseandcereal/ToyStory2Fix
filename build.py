#!/usr/bin/env python3
"""Build the x86 ASI and its ZIP with clang-cl, llvm-rc and lld-link."""

import argparse
import os
import re
import shutil
import subprocess
import zipfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parent
BUILD = ROOT / "build"
NAME = "ToyStory2Fix"
SOURCES = ["source/dllmain.cpp", "source/GameplayFixes.cpp", "source/Display.cpp",
           "source/Movement.cpp", "source/Controller.cpp", "source/Sound.cpp", "external/hooking/Hooking.Patterns.cpp"]
INCLUDES = ["external/hooking", "external/injector/include", "external/inireader", "external/SDL3/include"]
LIBRARIES = ["external/SDL3/lib/x86/SDL3.lib", "kernel32.lib", "user32.lib", "gdi32.lib", "shell32.lib", "ole32.lib", "winmm.lib", "delayimp.lib"]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("sdk", type=Path, metavar="SDK_DIR",
                        help="x86 xwin SDK directory: crt/{include,lib/x86} and sdk/{include/{ucrt,shared,um},lib/{ucrt,um}/x86}")
    parser.add_argument("-j", "--jobs", type=int, default=min(4, os.cpu_count() or 1), help="parallel compilations")
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error("jobs must be positive")
    sdk = args.sdk.resolve()
    if not (sdk / "crt/lib/x86/libcmt.lib").is_file():
        parser.error(f"missing x86 MSVC SDK libraries in {sdk}")

    resource_script = (ROOT / "source/Version.rc").read_text(encoding="ascii")
    match = re.search(r'^#define TS2FIX_VERSION "(\d+\.\d+\.\d+)"$', resource_script, re.MULTILINE)
    if not match:
        parser.error('expected TS2FIX_VERSION in source/Version.rc to be "MAJOR.MINOR.PATCH"')
    version = match.group(1)

    scripts = BUILD / "scripts"
    objects = BUILD / "obj"
    scripts.mkdir(parents=True, exist_ok=True)
    objects.mkdir(exist_ok=True)
    output = scripts / f"{NAME}.asi"

    compiler = ["clang-cl", "--target=i686-pc-windows-msvc", "/X", "/std:c++17", "/EHsc", "/MT", "/O2",
                "/DNDEBUG", "/D_WIN32_WINNT=0x0600",  # Windows Vista
                "/DWIN32_LEAN_AND_MEAN=", "/D_USE_MATH_DEFINES",  # "=": Hooking.Patterns.cpp defines the first one as empty too
                "/Zc:char8_t", "-Wno-c++11-narrowing"]  # /Zc:char8_t: IniReader.h uses std::u8string
    compiler += [f"/I{ROOT / path}" for path in INCLUDES]
    for include in ("crt/include", "sdk/include/ucrt", "sdk/include/shared", "sdk/include/um"):
        compiler += ["/imsvc", sdk / include]
    linker = ["lld-link", "/machine:x86", "/opt:ref", "/opt:icf", "/nodefaultlib:libucrt.lib", "/defaultlib:ucrt.lib"]
    for library in ("crt/lib/x86", "sdk/lib/ucrt/x86", "sdk/lib/um/x86"):
        linker.append(f"/libpath:{sdk / library}")

    resource = objects / "Version.res"
    subprocess.run(["llvm-rc", "/I", sdk / "sdk/include/um", "/I", sdk / "sdk/include/shared",
                    "/d", f"TS2FIX_VERSION_NUMBERS={version.replace('.', ',')},0", "/fo", resource, "Version.rc"],
                   cwd=ROOT / "source", check=True)

    def compile_source(source):
        obj = objects / (source.stem + ".obj")
        print(f"Compiling {source.name}", flush=True)
        subprocess.run([*compiler, "/c", source.relative_to(ROOT), f"/Fo{obj}"], cwd=ROOT, check=True)
        return obj

    with ThreadPoolExecutor(max_workers=args.jobs) as pool:
        compiled = list(pool.map(compile_source, [ROOT / source for source in SOURCES]))
    # Embed common PE metadata when linking
    subprocess.run([*linker, "/dll", "/noimplib", f"/out:{output}", "/delayload:SDL3.dll", "/release",
                    "/debug", f"/pdb:{objects / NAME}.pdb", f"/pdbaltpath:{NAME}.pdb", "/ignore:4099",
                    *compiled, resource, *LIBRARIES], cwd=ROOT, check=True)
    config = shutil.copyfile(ROOT / f"data/scripts/{NAME}.ini", scripts / f"{NAME}.ini")
    archive = BUILD / f"{NAME}.zip"
    with zipfile.ZipFile(archive, "w", zipfile.ZIP_DEFLATED) as package:
        for name in ("dsound.dll", "dsound.ini", "SDL3.dll"):
            package.write(ROOT / "data" / name, name)
        package.write(output, f"scripts/{NAME}.asi")
        package.write(config, f"scripts/{NAME}.ini")
    print(f"Built {output}\nPackaged {archive}")


if __name__ == "__main__":
    main()

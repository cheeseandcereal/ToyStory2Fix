# Toy Story 2 Fix
Toy Story 2 Fix is a program that fixes and enhances Toy Story 2 for the PC. Features include:
* Fixes the "Unable to Enumerate Device" error.
* Fixes the framerate issues that can occur on modern PCs.
* Fixes texture-mapping bugs and the disk launcher and Zurg behaviour at 60 FPS.
* Allows the player to immediately skip the ESRB and Copyright screens.
* Allows the game to be played in widescreen with no 3D stretching.
* Increases the render distance of levels.
* Works on every regional release of the game.
* Runs without the game's registry entries: the data and CD files are loaded from the folder of `toy2.exe`.
* Skips the graphics picker and starts in borderless fullscreen or a resizable window at a chosen resolution.
* Makes first-person Up look up and Down look down.
* Better controller support: right stick camera, bindable D-pad and triggers, controller use in the controls menu and shared bindings.

# Download
Get the latest version [from the releases page](https://github.com/cheeseandcereal/ToyStory2Fix/releases/latest). Extract the ZIP file into the folder you installed Toy Story 2 into.

# Configuration
You can enable or disable any part of the patch by opening the `scripts\ToyStory2Fix.ini` file and setting the options to `true` or `false`.

## Resolution/Display Config
The pre-game display setup/resolution picker is skipped, and replaced with controls in this program. Defaults:

```ini
Fullscreen = true
ResolutionWidth = auto
ResolutionHeight = auto
```

`auto` uses the resolution of the monitor the game starts on (up to a maximum of 1920x1080 in widescreen or 2048x1536 in 4:3).
You can override this, supplying a number value for both resolutions in any resolution you would like to override.

Fullscreen is non-exclusive "borderless", and preserves the aspect ratio of the selected resolution with black bars if necessary.
In windowed mode (`Fullscreen = false`), the image stretches to fills the window, but resizing the window manually maintains the aspect ratio of the selected resolution. "auto" always selects 4:3 aspect ratios in windowed mode unless ResolutionWidth/ResolutionHeight are overridden.

Command-line options are supported and override the ini i.e.:

```text
toy2.exe --windowed -w 640 -h 480
toy2.exe --fullscreen -w 1600 -h 900
```

# Building
## Windows
Run `premake5.bat`, then build `build\ToyStory2Fix.sln` (Release, Win32) with Visual Studio.

## Linux
Requires `clang-cl`, `lld-link` and an unpacked MSVC/Windows SDK (for example from [xwin](https://github.com/Jake-Shadle/xwin)) laid out as `crt/{include,lib/x86}` and `sdk/{include/{ucrt,shared,um},lib/{ucrt,um}/x86}`:

```bash
python3 build-linux.py /path/to/sdk
```

This writes `data/scripts/ToyStory2Fix.asi` and packages `build/ToyStory2Fix.zip`.

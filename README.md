# Toy Story 2 Fix

Toy Story 2 Fix is a program that fixes and enhances Toy Story 2 for the PC. Features include (but are not limited to):

* Fixes the "Unable to Enumerate Device" error.
* Fixes various framerate issues, reduce lag frames, and reduce input latency.
* Bypasses registry lookups, allowing for a true "portable" mode.
* Reworked windows, allowing either borderless fullscreen or windowed mode natively.
* Automatic resolution selection (or manual in the config), skipping pre-game resolution picker.
* Allows the game to be played in widescreen, fixing stretching of the 3D game and some other elements.
* Bypasses registry lookups, allowing for a true "portable" mode.
* Skips intro splash screens and go straight to main menu.
* Reduces load times in various places.
* Allows setting the game's starting volume.
* Various gameplay fixes for 60fps, removing unintended bugs including disk targeting, slopes/tilting platforms, floating emeny retreating, fan/conveyor speed, and more.
* Better controller support: right stick camera, bindable D-pad and triggers, controller use in the controls menu, shared bindings, allow uninverting first-person mode.
* Automatically reset/re-initialize various things like airport fans and tarmac puzzle cutscene which normally require restarting the game.
* Fixes some texture mapping/flickering bugs.
* Fixes stray lines of pixels at the edges of HUD icons and other 2D sprites.
* Optional ability to uncap texture size output limit and display/allow higher resolution textures.
* Works on every regional release of the game.

## Download

Get the latest version [from the releases page](https://github.com/cheeseandcereal/ToyStory2Fix/releases/latest). Extract the ZIP file into your Toy Story 2 game folder (alongside `toy2.exe`).

## Configuration

You can enable or disable any part of the patch by opening the `scripts\ToyStory2Fix.ini` file and setting the options to `true` or `false` (or in some cases, a number).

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
toy2.exe --windowed -w 1600 -h 900
toy2.exe --fullscreen -w 640 -h 480
```

## Building

### Windows

Run `premake5.bat`, then build `build\ToyStory2Fix.sln` (Release, Win32) with Visual Studio.

### Linux

Requires `clang-cl`, `lld-link` and an unpacked MSVC/Windows SDK (for example from [xwin](https://github.com/Jake-Shadle/xwin)) laid out as `crt/{include,lib/x86}` and `sdk/{include/{ucrt,shared,um},lib/{ucrt,um}/x86}`:

```bash
python3 build-linux.py /path/to/sdk
```

This writes `data/scripts/ToyStory2Fix.asi` and packages `build/ToyStory2Fix.zip`.

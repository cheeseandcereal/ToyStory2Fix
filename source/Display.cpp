#include "stdafx.h"
#include "Features.h"
#include <algorithm>
#include <cfloat>
#include <cstdio>
#include <d3d.h>
#include <initializer_list>
#include <shellapi.h>
#include <shobjidl.h>

namespace
{
    // Enumeration records built by the game, as consumed by its graphics picker
    struct Device
    {
        uint8_t reserved[0x3C];
        D3DDEVICEDESC caps;
        int32_t hardware;
        int32_t supportsCurrentMode;
        int32_t windowed;
        void* selectedMode;
        void* modes;
        Device* next;
    };
    static_assert(offsetof(Device, hardware) == 0x138);

    struct Driver
    {
        GUID guid;
        GUID* guidPointer; // null for the primary DirectDraw driver
        uint8_t reserved[0x58];
        uint32_t caps2;
        uint8_t reserved2[0x308];
        Device* selectedDevice;
        Device* devices;
        Driver* next;
    };

    Driver** drivers;
    Driver** selectedDriver;
    bool originalActivationRange, uncapTextureSize;
    bool fullscreen = true;
    int width, height; // nonpositive dimensions are automatic
    float aspectScale; // (4/3) / (render width / render height): the width of a 4:3 picture as a fraction of the render width
    float* canvasWidth; // the width of the game's 2D canvas: 512 in a level, on the level select and on the save pages, 320 on the other screens
    int (__cdecl* initDisplay)(HWND, void*, Device*, void*, uint32_t);
    using ErrorHandler = void (__cdecl*)(const char* format, ...);
    ErrorHandler (__cdecl* getErrorHandler)(const char* file, int line);
    DWORD* suppressErrorDialog;
    uint8_t** context; // the game's display context
    WNDPROC wndProc;

    void ApplyWidescreen(uint32_t renderWidth, uint32_t renderHeight);

    // Replaces the picker dialog: primary driver, first hardware device able to render the desktop mode in 32-bit windowed mode
    void __cdecl SelectDevice()
    {
        for (Driver* driver = *drivers; driver; driver = driver->next) {
            if (driver->guidPointer || !(driver->caps2 & DDCAPS2_CANRENDERWINDOWED))
                continue;
            for (Device* device = driver->devices; device; device = device->next) {
                if (device->hardware && device->supportsCurrentMode && (device->caps.dwDeviceRenderBitDepth & DDBD_32)) {
                    device->windowed = 1;
                    driver->selectedDevice = device;
                    *selectedDriver = driver;
                    return;
                }
            }
        }
    }

    // Some DirectDraw wrappers stretch to the whole client regardless of the Blt destination.
    void FitFullscreenClient(RECT& rect)
    {
        int w = rect.right - rect.left, h = rect.bottom - rect.top;
        if (w <= 0 || h <= 0 || width <= 0 || height <= 0) return;
        int fittedWidth = int(std::clamp<int64_t>(int64_t(h) * width / height, 1, w));
        int fittedHeight = int(std::clamp<int64_t>(int64_t(w) * height / width, 1, h));
        rect.left += (w - fittedWidth) / 2;
        rect.top += (h - fittedHeight) / 2;
        rect.right = rect.left + fittedWidth;
        rect.bottom = rect.top + fittedHeight;
    }

    LRESULT CALLBACK WndProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam)
    {
        if (fullscreen && IsIconic(hwnd)) return CallWindowProc(wndProc, hwnd, message, wParam, lParam);
        if (fullscreen && message == WM_NCHITTEST) return HTCLIENT; // clicks on the bars can activate the game
        if (fullscreen && message == WM_NCCALCSIZE) {
            FitFullscreenClient(*(RECT*)lParam); // both forms of WM_NCCALCSIZE start with the proposed rectangle
            return 0;
        }
        if (fullscreen && message == WM_NCPAINT) {
            WINDOWINFO info = { sizeof(info) };
            if (GetWindowInfo(hwnd, &info) && !EqualRect(&info.rcWindow, &info.rcClient)) {
                OffsetRect(&info.rcClient, -info.rcWindow.left, -info.rcWindow.top);
                OffsetRect(&info.rcWindow, -info.rcWindow.left, -info.rcWindow.top);
                if (HDC dc = GetWindowDC(hwnd)) {
                    if (ExcludeClipRect(dc, info.rcClient.left, info.rcClient.top, info.rcClient.right, info.rcClient.bottom) > NULLREGION)
                        FillRect(dc, &info.rcWindow, (HBRUSH)GetStockObject(BLACK_BRUSH));
                    ReleaseDC(hwnd, dc);
                }
            }
            return 0;
        }
        if (!fullscreen && message == WM_SIZING) {
            RECT& drag = *(RECT*)lParam; // proposed window rectangle, frame included
            RECT frame = {};
            AdjustWindowRect(&frame, WS_OVERLAPPEDWINDOW, FALSE);
            int frameWidth = frame.right - frame.left, frameHeight = frame.bottom - frame.top;
            if (wParam == WMSZ_TOP || wParam == WMSZ_BOTTOM) {
                drag.right = drag.left + (drag.bottom - drag.top - frameHeight) * width / height + frameWidth;
            } else {
                int dragHeight = (drag.right - drag.left - frameWidth) * height / width + frameHeight;
                if (wParam == WMSZ_TOPLEFT || wParam == WMSZ_TOPRIGHT) drag.top = drag.bottom - dragHeight;
                else drag.bottom = drag.top + dragHeight;
            }
            return TRUE;
        }
        if (message == WM_WINDOWPOSCHANGED && *context) {
            RECT& dest = *(RECT*)(*context + 0x10);
            GetClientRect(hwnd, &dest);
            MapWindowPoints(hwnd, NULL, (POINT*)&dest, 2);
        }
        return CallWindowProc(wndProc, hwnd, message, wParam, lParam);
    }

    void SetAutoResolution(const RECT& monitor)
    {
        const int monitorWidth = monitor.right - monitor.left;
        const int monitorHeight = monitor.bottom - monitor.top;
        if (width > 0 || height > 0) {
            if (width <= 0) width = monitorWidth;
            if (height <= 0) height = monitorHeight;
            return;
        }

        const std::initializer_list<SIZE> modes4x3 = {
            {800, 600}, {1024, 768}, {1152, 864}, {1280, 960}, {1440, 1080}, {1600, 1200}, {2048, 1536}
        };
        const std::initializer_list<SIZE> modes16x9 = {
            {1024, 576}, {1280, 720}, {1366, 768}, {1600, 900}, {1920, 1080}
        };
        const auto& modes = fullscreen ? modes16x9 : modes4x3;
        const int margin = fullscreen ? 0 : 1; // windowed selects strictly smaller, fullscreen is equal or smaller
        SIZE selected = *modes.begin();
        for (SIZE mode : modes) {
            if (mode.cx + margin > monitorWidth || mode.cy + margin > monitorHeight) break;
            selected = mode;
        }
        width = selected.cx;
        height = selected.cy;
    }

    // Replaces the display constructor call: place the window on its monitor, then build the game's windowed DirectDraw chain
    int __cdecl InitDisplay(HWND hwnd, void* driver, Device* device, void* mode, uint32_t flags)
    {
        MONITORINFO monitor = { sizeof(monitor) };
        GetMonitorInfo(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &monitor);
        RECT bounds = monitor.rcMonitor;
        SetAutoResolution(bounds);
        wndProc = (WNDPROC)SetWindowLongPtr(hwnd, GWLP_WNDPROC, (LONG_PTR)WndProc);
        if (!fullscreen) {
            SetClassLongPtr(hwnd, GCLP_HCURSOR, (LONG_PTR)LoadCursor(NULL, IDC_ARROW));
            SetWindowLong(hwnd, GWL_STYLE, WS_OVERLAPPEDWINDOW | WS_VISIBLE);
            bounds = { 0, 0, width, height };
            AdjustWindowRect(&bounds, WS_OVERLAPPEDWINDOW, FALSE);
            OffsetRect(&bounds, monitor.rcWork.left - bounds.left, monitor.rcWork.top - bounds.top);
        }
        SetWindowPos(hwnd, HWND_NOTOPMOST, bounds.left, bounds.top, bounds.right - bounds.left, bounds.bottom - bounds.top, SWP_FRAMECHANGED);
        if (fullscreen) {
            // The taskbar's fullscreen detection uses the client area, which excludes the bars.
            ITaskbarList2* taskbar;
            if (SUCCEEDED(CoCreateInstance(__uuidof(TaskbarList), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&taskbar)))) {
                if (SUCCEEDED(taskbar->HrInit())) taskbar->MarkFullscreenWindow(hwnd, TRUE);
                taskbar->Release();
            }
        }
        int result = initDisplay(hwnd, driver, device, mode, flags);
        if (result < 0) {
            if (!getErrorHandler) return result;
            ShowWindow(hwnd, SW_HIDE); // The game window can cover the ownerless error dialog.
            if (suppressErrorDialog) *suppressErrorDialog = 0;
            auto throwError = getErrorHandler("ToyStory2Fix/source/Display.cpp", __LINE__);
            const auto code = static_cast<unsigned int>(result);
            DWORD renderWidth = width, renderHeight = height;
            if (flags & 1) { // native exclusive mode
                const auto* selectedMode = static_cast<const DDSURFACEDESC2*>(mode);
                if (!selectedMode) {
                    throwError("Display initialization failed (0x%08X).", code);
                    return result;
                }
                renderWidth = selectedMode->dwWidth;
                renderHeight = selectedMode->dwHeight;
            }
            const char* message = result == DDERR_OUTOFVIDEOMEMORY
                ? "DirectDraw ran out of video memory at the requested resolution of %lux%lu (0x%08X).\r\n\r\n"
                  "If you use dgVoodoo, increase VRAM on the DirectX tab (and apply), then restart the game."
                : "Display initialization failed at the requested resolution of %lux%lu (0x%08X).";
            throwError(message, renderWidth, renderHeight, code);
            return result;
        }
        // Direct3D sets the x87 FPU to single precision when this game creates its device, so we force the same here to ensure consistency regardless of DDraw implement/wrapper.
        _controlfp(_PC_24, _MCW_PC);
        if (uncapTextureSize && device->hardware) { // the software rasterizer requires 256-pixel rows
            const DWORD hardwareLimit = std::min<DWORD>(device->caps.dwMaxTextureWidth, device->caps.dwMaxTextureHeight);
            auto pattern = hook::pattern("8B 0D ? ? ? ? 3B C1 7C 02 8B C1 8B 74 24 24 33 D2"); //4B0714
            if (hardwareLimit && pattern.size() == 1) {
                uint32_t side = 16384; // 32768 * 32768 * 4 would wrap the game's 32-bit RGBA buffer size.
                while (side > hardwareLimit) side /= 2;
                **pattern.get_first<uint32_t*>(2) = side;
            }
        }
        const auto* renderSize = (const uint32_t*)(*context + 0x08); // backbuffer width and height
        ApplyWidescreen(renderSize[0], renderSize[1]);
        return result;
    }

    // Replaces GetClientRect(hwnd, &context->source): the back buffer and Blt source use the configured size
    void __cdecl SetSourceRect(uint8_t* context)
    {
        *(RECT*)(context + 0x20) = { 0, 0, width, height };
    }

    // Replaces the primary surface Lock in the game's pixel format query, which only reads the description
    // This fixes flickering during certain in-game screen transitions when using wine + d7vk
    int __cdecl DescribePrimary(DDSURFACEDESC2* description)
    {
        return (*(IDirectDrawSurface4**)(*context + 0x30))->GetSurfaceDesc(description);
    }

    namespace Sky
    {
        float tileDivisor, scroll; // read by the game: canvasWidth adjusted for the tile width (a tile spans textureWidth / canvasWidth of the screen width), screen widths scrolled per full turn
        const float pitchDivisor = 0.75f * 3.0f / (4.0f * (float)M_PI); // replaces aspect * 3/(4 pi): the vertical view is unchanged
        void (__cdecl* update)(int pitch, int yaw);

        void __cdecl Update(int pitch, int yaw)
        {
            tileDivisor = *canvasWidth / aspectScale;
            update(pitch, yaw);
        }
    }

    namespace Frustum
    {
        struct Camera { float matrix[16], fov, aspect; };
        struct SpherePlanes { float planes[6][4]; }; // the sphere test reads planes 2-7 of the eight camera planes
        const SpherePlanes* renderPlanes;
        SpherePlanes gameplayPlanes;
        void (__cdecl* build)(Camera*);

        void __cdecl Build(Camera* camera)
        {
            const float aspect = camera->aspect;
            camera->aspect = 0.75f;
            build(camera);
            gameplayPlanes = *renderPlanes;
            camera->aspect = aspect;
            build(camera);
        }
    }

    namespace Sprites
    {
        // A queued 2D sprite of the game: x and width are fractions of the render width
        struct Sprite { uint8_t reserved[0x0C]; float x; uint8_t reserved2[0x30]; float width; };
        static_assert(offsetof(Sprite, width) == 0x40);
        int16_t narrow; // set by the HUD function (as a word) or the dialog box call, cleared before the frame is rendered: sprites queued meanwhile are narrowed
        int16_t* flares; // the game's flag, set while it queues the sprites of its lens flares
        float flareCanvas; // the lens flare function's canvas width: 512 units across a 4:3 picture of the same height
        const int32_t* levelFile; // the game's level file index: 1-15 in a level, 16 on the level select, the save pages and the movie viewer
        int levelSelect; // 1 while the level select renders its scene and queues the sprites in front of its frame, 2 while it queues the frame
        float origin = 0.5f; // the x that keeps its place: 0 left edge, 0.5 center, 1 right edge
        // By HUD widget. The HUD function handles widget 7 last, which leaves 0.5 for everything queued outside the widgets.
        const float origins[10] = { 0, 1, 0, 1, 1, 1, 0.5f, 0.5f, 1, 1 };
        void* slideWidget; // the game's function that slides a HUD widget in or out, after the replaced instructions
        void (__cdecl* queue)(Sprite*);
        void (__cdecl* updateSubtitleBox)();
        void (__cdecl* renderLevelSelect)(int);
        void (__cdecl* drawFrame)();

        // True for a sprite to narrow that is queued outside a level: all but the level select's frame, the movie viewer's sprites and a sprite as wide as the screen.
        bool OutsideLevel(const Sprite* sprite)
        {
            if (levelSelect == 2 || sprite->width >= 1.0f) return false;
            if (*levelFile != 16) return *canvasWidth == 320.0f; // 512 in a level, 320 on the other screens
            // Level file 16: 512 on the level select and the save pages. The movie viewer (320) has no backdrop behind its sprites and stays as it is.
            return *canvasWidth == 512.0f && sprite->x < 1.0f && sprite->x + sprite->width > 0.0f; // a sprite wholly beside the screen stays there: the level select parks two text lines left of it
        }

        // Queue, UpdateSubtitleBox, RenderLevelSelect and DrawFrame end in a call that the compiler emits as a jump: the game's function runs at its original stack depth.
        void __cdecl Queue(Sprite* sprite)
        {
            if (narrow || *flares || OutsideLevel(sprite)) {
                float fixed = origin;
                if (*flares) fixed = 0; // lens flare sprites are laid out on flareCanvas, which starts at the left screen edge
                else if (levelSelect == 1 && sprite->x < 0.25f) fixed = 0.045f; // the level select's token total and left arrow: the inner edge of the frame's left bar
                else if (levelSelect == 1 && sprite->x > 0.75f) fixed = 0.958f; // its right arrow: the inner edge of the right bar
                sprite->x = fixed + (sprite->x - fixed) * aspectScale;
                sprite->width *= aspectScale;
            }
            queue(sprite);
        }

        void __cdecl UpdateSubtitleBox() { narrow = 1; updateSubtitleBox(); }
        void __cdecl EndNarrow() { narrow = 0; }
        void __cdecl RenderLevelSelect(int effects) { levelSelect = 1; renderLevelSelect(effects); }
        void __cdecl DrawFrame() { levelSelect = 2; drawFrame(); }
        void __cdecl EndFrame() { levelSelect = 0; }

        // The HUD function queues each widget's sprites between the widget's slide call and the next one.
        __declspec(naked) void SetWidgetOrigin()
        {
            __asm {
                push esi                        // replaced instructions
                mov esi, [esp + 8]              // widget
                mov eax, origins[esi * 4]
                mov origin, eax
                jmp dword ptr [slideWidget]
            }
        }
    }

    // A queued 2D sprite's texture rectangle starts on texel edges, so a pixel centred on the sprite's left or top edge can sample the texel before it: those two
    // edges move inwards. Corners from 0x48: bottom left, top left, bottom right, top right. The call at the end is emitted as a jump, as in the wrappers above.
    void (__cdecl* queueSprite)(float*);
    void __cdecl InsetSprite(float* sprite)
    {
        static constexpr float inset = 1.0f / 65536.0f;
        float* uv = sprite + 0x48 / sizeof(float);
        const float u = uv[4] < uv[0] ? -inset : inset, v = uv[1] < uv[3] ? -inset : inset; // towards the opposite edge
        uv[0] += u; uv[2] += u;
        uv[3] += v; uv[7] += v;
        queueSprite(sprite);
    }

    void ApplyWidescreen(uint32_t renderWidth, uint32_t renderHeight)
    {
        const float aspect = float(renderWidth) / float(renderHeight);
        const float cameraAspect = 1.0f / aspect;
        aspectScale = (4.0f / 3.0f) / aspect;
        auto pattern = hook::pattern("C7 40 44 00 00 40 3F"); //4CE08F
        injector::WriteMemory(pattern.get_first(3), cameraAspect, true); // mov [eax+44h], height/width

        // Match the tile width, scroll per turn and vertical pitch on a 4:3 screen of the same height.
        Sky::scroll = 4.0f * (float)M_PI / 3.0f * aspectScale;
        pattern = hook::pattern("D8 35 ? ? ? ? 8B 10 83 C4 18"); //48F295
        canvasWidth = *pattern.get_first<float*>(2);
        injector::WriteMemory(pattern.get_first(2), &Sky::tileDivisor, true); // fdiv [canvasWidth]
        pattern = hook::pattern("D8 0D ? ? ? ? D9 1D ? ? ? ? D9 05 ? ? ? ? D8 05"); //48F323
        injector::WriteMemory(pattern.get_first(2), &Sky::scroll, true); // fmul [4 pi / 3]
        pattern = hook::pattern("D9 42 44 D8 0D ? ? ? ? D8 3D ? ? ? ? DB 05"); //48F3B4
        injector::WriteMemory<uint16_t>(pattern.get_first(0), 0x05D9, true); // fld [camera aspect]; fmul [3 / (4 pi)] -> fld [pitchDivisor]
        injector::WriteMemory(pattern.get_first(2), &Sky::pitchDivisor, true);
        injector::MakeNOP(pattern.get_first(6), 3);
        pattern = hook::pattern("50 51 E8 ? ? ? ? 6A 00 E8 ? ? ? ? 6A 01 E8"); //441250
        Sky::update = injector::MakeCALL(pattern.get_first(2), Sky::Update).get();

        // Queued 2D sprites and text keep the proportions of a 4:3 screen of the same height, in a level and on the screens around it. A sprite as wide as the screen, the level select's frame and the movie viewer stretch with the screen.
        if (aspectScale < 1.0f) {
            pattern = hook::pattern("33 C0 66 39 05 ? ? ? ? A3 ? ? ? ? 74 2B"); //44F19F
            Sprites::flares = *pattern.get_first<int16_t*>(5); // cmp [flag], ax in the lens flare function
            // The game dims and shrinks a lens flare with its light's distance from the canvas center. On flareCanvas that distance is the one of a 4:3 screen.
            Sprites::flareCanvas = 512.0f * 0.75f * renderWidth / renderHeight;
            pattern = hook::pattern("D9 05 ? ? ? ? D8 4C 24 44 83 C4 10 D9 5C 24 10"); //44F5DF
            injector::WriteMemory(pattern.get_first(2), &Sprites::flareCanvas, true); // fld [canvasWidth] in the lens flare function
            pattern = hook::pattern("BB 00 01 00 00 BD 80 00 00 00 8D 14 F5 00 00 00 00"); //44F643
            injector::WriteMemory<int32_t>(pattern.get_first(1), lround(Sprites::flareCanvas / 2), true); // mov ebx, 256: the canvas center
            pattern = hook::pattern("81 FF 00 00 00 80 5F 56 75 0A E8 ? ? ? ? 83 C4 04 5E C3 E8 ? ? ? ? 83 C4 04 5E C3"); //4B8D97
            Sprites::queue = injector::MakeCALL(pattern.get_first(20), Sprites::Queue).get(); // every queued 2D sprite
            pattern = hook::pattern("39 2D ? ? ? ? 74 0A E8 ? ? ? ? A1 ? ? ? ? 8B 0D ? ? ? ? 8B 15"); //402AA9
            Sprites::updateSubtitleBox = injector::MakeCALL(pattern.get_first(8), Sprites::UpdateSubtitleBox).get(); // dialog box
            pattern = hook::pattern("BB 05 00 00 00 3B C7 66 89 1D ? ? ? ? 74 09"); //49FD75
            injector::WriteMemory(pattern.get_first(10), &Sprites::narrow, true); // the HUD function's store of 5 to a widget timer that nothing reads: mov [timer], bx
            pattern = hook::pattern("E8 ? ? ? ? E8 ? ? ? ? E8 ? ? ? ? E8 ? ? ? ? 6A 01 E8 ? ? ? ? 83 C4 04 5F 5E C3"); //49E307
            injector::MakeCALL(pattern.get_first(15), Sprites::EndNarrow); // no-op call before RenderGame, which queues the full-width sprites
            pattern = hook::pattern("E8 ? ? ? ? E8 ? ? ? ? E8 ? ? ? ? 6A 01 E8 ? ? ? ? 83 C4 08 E8 ? ? ? ? 5F 5E 5D 5B 83 C4 20 C3"); //49E5E6
            injector::MakeCALL(pattern.get_first(10), Sprites::EndNarrow); // the same call in paused frames
            pattern = hook::pattern("66 83 3D ? ? ? ? 00 56 8B 74 24 08 0F 85 9D 00 00 00"); //49FC60
            Sprites::slideWidget = pattern.get_first(13);
            injector::MakeJMP(pattern.get_first(8), Sprites::SetWidgetOrigin); // replaces push esi; mov esi, [esp+8]
            pattern = hook::pattern("C7 05 ? ? ? ? 10 00 00 00 C7 05 ? ? ? ? 38 00 00 00"); //453CF9
            Sprites::levelFile = *pattern.get_first<int32_t*>(2); // mov [level file], 16 before the level select
            pattern = hook::pattern("6A 01 E8 ? ? ? ? 8B 7C 24 14 83 C4 04 33 F6 85 FF"); //4394CA
            Sprites::renderLevelSelect = injector::MakeCALL(pattern.get_first(2), Sprites::RenderLevelSelect).get(); // the level select's call of RenderGame
            pattern = hook::pattern("68 C0 01 00 00 E8 ? ? ? ? 83 C4 10 E8 ? ? ? ? E8 ? ? ? ? 85 DB"); //439774
            Sprites::drawFrame = injector::MakeCALL(pattern.get_first(13), Sprites::DrawFrame).get(); // the level select's frame
            injector::MakeCALL(pattern.get_first(18), Sprites::EndFrame); // no-op call behind it
        }

        if (!originalActivationRange || cameraAspect == 0.75f) return;

        // Actors and grapple targets share this sphere test. World geometry uses a separate one.
        pattern = hook::pattern("E8 ? ? ? ? 83 C4 08 A9 55 55 55 55 75 04 80 4E 40 01"); //447CEA
        auto sphereTest = injector::GetBranchDestination(pattern.get_first(0));
        auto planeOperand = sphereTest + 0x19; // mov ebx, first tested plane
        Frustum::renderPlanes = injector::ReadMemory<Frustum::SpherePlanes*>(planeOperand);
        injector::WriteMemory(planeOperand, &Frustum::gameplayPlanes, true);
        pattern = hook::pattern("E8 ? ? ? ? 83 C4 1C 5F 5E 81 C4 C0 00 00 00 C3"); //4BBBE8
        Frustum::build = injector::MakeCALL(pattern.get_first(0), Frustum::Build).get();

        // The respawn sight test divides by half the screen width on both axes.
        static const int32_t respawnHalfWidth = std::max<uint32_t>(1, renderHeight * 2 / 3);
        pattern = hook::pattern("C1 E0 08 99 F7 3D ? ? ? ? 8B D8 8B 44 24 10"); //448FC3
        injector::WriteMemory(pattern.get_first(6), &respawnHalfWidth, true);
    }
}

void Display::Install(CIniReader& iniReader)
{
    /* Allow 32-bit modes regardless of registry settings - thanks hdc0 */
    // Always on: automatic device selection needs the desktop's 32-bit modes enumerated
    auto pattern = hook::pattern("74 0B 5E 5D B8 01 00 00 00"); //4ACA44
    injector::WriteMemory<uint8_t>(pattern.get_first(0), '\xEB', true);

    /* Skip the graphics picker and select a device automatically */
    pattern = hook::pattern("A1 ? ? ? ? B9 ? ? ? ? 85 C0 74 10 8D 88 80 03 00 00"); //4AC6FD
    drivers = *pattern.get_first<Driver**>(1);
    pattern = hook::pattern("8B 0D ? ? ? ? 85 C9 75 06 B8 01 00 00 81"); //4ACFC0
    selectedDriver = *pattern.get_first<Driver**>(2);
    pattern = hook::pattern("E8 ? ? ? ? 8D 44 24 00 8D 4C 24 04 50 51 E8"); //412B9B
    injector::MakeCALL(pattern.get_first(0), SelectDevice);

    /* Render at a fixed size into a borderless fullscreen or resizable window */
    originalActivationRange = iniReader.ReadBoolean(INI_KEY, "OriginalActivationRange", true);
    uncapTextureSize = iniReader.ReadBoolean(INI_KEY, "UncapTextureSize", false);
    fullscreen = iniReader.ReadBoolean(INI_KEY, "Fullscreen", true);
    width = iniReader.ReadInteger(INI_KEY, "ResolutionWidth", 0); // "auto" reads as 0
    height = iniReader.ReadInteger(INI_KEY, "ResolutionHeight", 0);
    int argc;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc); // --fullscreen, --windowed, -w N, -h N override the INI
    for (int i = 1; i < argc; i++) {
        if (!_wcsicmp(argv[i], L"--fullscreen")) fullscreen = true;
        else if (!_wcsicmp(argv[i], L"--windowed")) fullscreen = false;
        else if (!_wcsicmp(argv[i], L"-w") && i + 1 < argc) width = _wtoi(argv[++i]);
        else if (!_wcsicmp(argv[i], L"-h") && i + 1 < argc) height = _wtoi(argv[++i]);
    }
    LocalFree(argv);
    SetProcessDPIAware();
    pattern = hook::pattern("6A 51 52 50 8B 08 FF 51 50"); //408DE2
    injector::WriteMemory<uint8_t>(pattern.get_first(1), DDSCL_NORMAL, true); // no exclusive mode while enumerating
    pattern = hook::pattern("8B 0D ? ? ? ? 6A 03 51 FF 15"); //412CA4
    injector::WriteMemory<uint8_t>(pattern.get_first(7), SW_SHOW, true); // SW_MAXIMIZE would override the window placement
    pattern = hook::pattern("8D 46 20 50 8B 06 50 FF D5"); //4AF25E
    char sourceRect[] = {0x56, 0xE8, 0, 0, 0, 0, 0x83, 0xC4, 0x04}; // push esi (context); call SetSourceRect; add esp, 4
    injector::WriteMemoryRaw(pattern.get_first(0), sourceRect, sizeof(sourceRect), true);
    injector::MakeCALL(pattern.get_first(1), SetSourceRect);
    // The native fatal handler writes toy2.err, shows a dialog unless suppressed, and exits.
    pattern = hook::pattern("68 ? ? ? ? 6A 67 68 ? ? ? ? E8 ? ? ? ? 83 C4 08 FF D0 83 C4 04"); //412B82
    if (pattern.size() == 1)
        getErrorHandler = injector::GetBranchDestination(pattern.get_first(12), false).get();
    pattern = hook::pattern("85 C0 75 0A C7 05 ? ? ? ? 01 00 00 00 8B 81 38 01 00 00"); //412BFF
    if (pattern.size() == 1)
        suppressErrorDialog = *pattern.get_first<DWORD*>(6);
    pattern = hook::pattern("8B 44 24 14 50 51 E8 ? ? ? ? 83 C4 14 85 C0"); //412CC6
    initDisplay = injector::MakeCALL(pattern.get_first(6), InitDisplay).get();
    pattern = hook::pattern("8B 0D ? ? ? ? E9 ? ? ? ? 90 90 90 90 90 8B 0D ? ? ? ? E9"); //4ABD30
    context = *pattern.get_first<uint8_t**>(2);
    if (!fullscreen) {
        pattern = hook::pattern("8B 35 ? ? ? ? 6A 00 FF D6 85 C0 7C 08 6A 00 FF D6 85 C0 7D F8"); //412E49
        injector::WriteMemory<uint16_t>(pattern.get_first(0), 0x14EB, true); // jmp over the ShowCursor(FALSE) loop: windowed mode keeps the cursor
    }
    pattern = hook::pattern("8D 44 24 0C 57 50 C7 44 24 14 7C 00 00 00 E8 ? ? ? ? 8B 4C 24 38"); //4BCE06
    injector::MakeCALL(pattern.get_first(14), DescribePrimary); // primary Lock -> GetSurfaceDesc
    pattern = hook::pattern("E8 ? ? ? ? 8B 0D ? ? ? ? 8B 15 ? ? ? ? 89 2D ? ? ? ? 89 35 ? ? ? ? 89 3D"); //4BCEAF
    injector::MakeNOP(pattern.get_first(0), 5); // the matching Unlock

    /* Fix "Unable to enumerate a suitable device - thanks hdc0 */
    pattern = hook::pattern("74 44 8B 8A 50 01 00 00 8B 91 64 03 00 00"); //4ACAC2
    injector::WriteMemory<uint8_t>(pattern.get_first(0), '\xEB', true);

    /* Increase Render Distance to Max */
    if (iniReader.ReadBoolean(INI_KEY, "IncreaseRenderDistance", true)) {
        pattern = hook::pattern("D9 44 24 04 D8 4C 24 04 D9 1D"); //4BC410
        float** flt_5088B0_addr = (float**)pattern.get_first(10);
        **flt_5088B0_addr = sqrtf(FLT_MAX); // large but finite, so later arithmetic cannot produce NaN
        injector::WriteMemory<uint16_t>(pattern.get_first(8), 0xD8DD, true); // fstp st(0): pop instead of storing, keeps the x87 stack balanced
        injector::MakeNOP(pattern.get_first(10), 4);
        pattern = hook::pattern("8B 44 24 04 83 F8 02 7F 08 85 C0 7D 09"); //4CDD10
        injector::WriteMemory<uint8_t>(pattern.get_first(7), 0xEB, true); // jg -> jmp: force high detail level regardless of saved graphics setting
    }

    /* Fix texture-mapping bugs */
    if (iniReader.ReadBoolean(INI_KEY, "TextureFix", true)) {
        static constexpr float bias = 1.0f / 65536.0f;
        // Move authored UVs off texel boundaries once, before texture animation or repeated uploads.
        pattern = hook::pattern("F6 C3 F0 74 17 57 6A 02 8D 4E 1C 6A 04 51 E8"); //4CBBD6
        auto readUVCall = pattern.get_first(14);
        static decltype(std::fread)* gameFread = injector::GetBranchDestination(readUVCall, false).get();
        injector::MakeCALL(readUVCall, +[](float* uv, size_t size, size_t count, std::FILE* stream) {
            const size_t read = gameFread(uv, size, count, stream);
            for (size_t i = 0; i < read; ++i)
                uv[i] += bias;
            return read;
        });

        // Rigid meshes and joints generate reflection U and V as (1 +/- dot(normal, axis)) * 0.5.
        static constexpr float reflectionOffset = 1.0f + 2.0f * bias;
        pattern = hook::pattern("D8 4C 24 ? DE C1 D8 ? ? ? ? ? D8 0D ? ? ? ? D9"); //4B7047, 4B706F, 4B77B9, 4B77E0
        if (pattern.size() == 4) {
            for (size_t i = 0; i < 4; ++i)
                injector::WriteMemory(pattern.get(i).get<void>(8), &reflectionOffset, true); // fadd or fsubr [1]
        }
    }

    /* Fix stray pixels at the left and top edges of 2D sprites */
    if (iniReader.ReadBoolean(INI_KEY, "SpriteFix", true)) {
        pattern = hook::pattern("81 FF 00 00 00 80 5F 56 75 0A E8 ? ? ? ? 83 C4 04 5E C3 E8 ? ? ? ? 83 C4 04 5E C3"); //4B8D97
        queueSprite = injector::MakeCALL(pattern.get_first(20), InsetSprite).get(); // every queued 2D sprite
    }
}

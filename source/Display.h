#pragma once
#include <algorithm>
#include <d3d.h>
#include <initializer_list>
#include <shobjidl.h>

namespace Display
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
    bool widescreen, originalActivationRange, uncapTextureSize;
    bool fullscreen = true;
    int width, height; // nonpositive dimensions are automatic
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
        const auto& modes = fullscreen && widescreen ? modes16x9 : modes4x3;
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
            auto throwError = getErrorHandler("ToyStory2Fix/source/Display.h", __LINE__);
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
        if (uncapTextureSize && device->hardware) { // the software rasterizer requires 256-pixel rows
            const DWORD hardwareLimit = std::min<DWORD>(device->caps.dwMaxTextureWidth, device->caps.dwMaxTextureHeight);
            auto pattern = hook::pattern("8B 0D ? ? ? ? 3B C1 7C 02 8B C1 8B 74 24 24 33 D2"); //4B0714
            if (hardwareLimit && pattern.size() == 1) {
                uint32_t side = 16384; // 32768 * 32768 * 4 would wrap the game's 32-bit RGBA buffer size.
                while (side > hardwareLimit) side /= 2;
                **pattern.get_first<uint32_t*>(2) = side;
            }
        }
        if (widescreen) {
            const auto* renderSize = (const uint32_t*)(*context + 0x08); // backbuffer width and height
            ApplyWidescreen(renderSize[0], renderSize[1]);
        }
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
}

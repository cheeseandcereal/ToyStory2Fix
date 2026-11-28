#include "stdafx.h"
#include "Display.h"
#include "Controller.h"
#include <mmsystem.h>
#include <shellapi.h>
#include <cfloat>
#include <cstring>

TIMECAPS tc;
LARGE_INTEGER Frequency;
LARGE_INTEGER PreviousTime, CurrentTime, ElapsedMicroseconds;
int sleepTime;
int framerateFactor;

uint32_t* speedMultiplier;
const uint8_t* tickParity;
const int32_t* demoMode;

namespace Sky
{
    float* imageWidth; // the level's sky image width; a tile spans textureWidth / imageWidth of the screen width
    float narrowing; // (4/3) / (width / height)
    float tileDivisor, scroll; // read by the game: imageWidth adjusted for the tile width, screen widths scrolled per full turn
    const float pitchDivisor = 0.75f * 3.0f / (4.0f * (float)M_PI); // replaces aspect * 3/(4 pi): the vertical view is unchanged
    void (__cdecl* update)(int pitch, int yaw);

    void __cdecl Update(int pitch, int yaw)
    {
        tileDivisor = *imageWidth / narrowing;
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

namespace Slide
{
    const uint32_t* startTime;
    int8_t* leftSlideOperand;
    int32_t* rightSlideOperand;
    const uint8_t* mainLoopCall;
    int32_t mainLoopOffset;
    int (__cdecl* tickSlide)(int);
    bool leftSlideVisible, rightSlideVisible;
    ULONGLONG checkedUntil = 0;

    int __cdecl TickLeftSlide(int widget)
    {
        const int slide = tickSlide(widget);
        const bool visible = slide > -32 && slide <= 0; // The top is 224 - slide in the 256-unit viewport.
        if (visible && !leftSlideVisible) {
            const uint32_t elapsedMilliseconds = timeGetTime() - *startTime;
            const int phase = (elapsedMilliseconds / 10000) % 3;
            injector::WriteMemory(leftSlideOperand, int8_t(26 - (2 * phase)), true);
            FlushInstructionCache(GetCurrentProcess(), leftSlideOperand, 1);
        }
        leftSlideVisible = visible;
        return slide;
    }

    int __cdecl TickRightSlide(int widget)
    {
        const int slide = tickSlide(widget);
        if (mainLoopCall && (*mainLoopCall != 0xE8 || std::memcmp(mainLoopCall + 1, &mainLoopOffset, sizeof(mainLoopOffset)) != 0))
            checkedUntil = GetTickCount64() + 180000;
        const bool visible = slide <= 0; // The game skips on a positive slide.
        if (visible && !rightSlideVisible) {
            injector::WriteMemory(rightSlideOperand, GetTickCount64() < checkedUntil ? 223 : 224, true);
            FlushInstructionCache(GetCurrentProcess(), rightSlideOperand, sizeof(*rightSlideOperand));
        }
        rightSlideVisible = visible;
        return slide;
    }
}

void* coinFloorTest; // the game's floor test for an enemy's coin, from cmp eax, ecx on

// The coin's bounce fits updates of two ticks: it rebounds from its floor with a speed that includes the gravity of both.
// In updates of one tick, the first tick of each pair of the coin's life moves it one tick of gravity less and has no floor contact, so the second ends as an update of two ticks does.
__declspec(naked) void CoinFloorTest() // no stack use: later in the frame the renderer reads the bytes below this stack pointer without writing them first
{
    __asm {
        shl eax, 5                      // replaced instructions: eax = Y of the coin's lower edge (down is positive). ecx: Y of its floor, esi: the coin
        add eax, edx
        mov edx, speedMultiplier
        cmp dword ptr [edx], 1          // ticks of the update
        jne done
        test byte ptr [esi + 24h], 1    // ticks left of 400: odd on a first tick
        jz done
        mov edx, [esi + 18h]            // gravity
        sub eax, edx
        sub eax, ecx                    // how far the edge is still under the floor
        jle lift
        cmp dword ptr [esi + 10h], 0    // speed
        jle lift
        add edx, eax                    // a falling coin waits on its floor
    lift:
        sub [esi + 4], edx              // Y
        mov eax, ecx                    // lower edge = floor: no contact
    done:
        jmp dword ptr [coinFloorTest]
    }
}

void (__cdecl* pushBuzz)(int index, int x, int y, int z);
int16_t* pendingPush; // three words: the push that Buzz's next update applies
int16_t pushed[3]; // the part of it that came through PushBuzz
const int* pushStrength; // 4096 when full: the game scales each push by it and zeroes it when the push points into a wall that Buzz touches
int pushStrengthStep = 256; // read by the game: what a push raises the strength by, 256 unless PushBuzz sets it

// The game sizes this push for an update of two ticks. Record what it adds to the pending push, for the update that applies it.
void __cdecl PushBuzz(int index, int x, int y, int z)
{
    for (int axis = 0; axis < 3; ++axis)
        pushed[axis] -= pendingPush[axis];
    const int periods = (*tickParity + *speedMultiplier) / 2; // two-tick periods that this update completes
    pushStrengthStep = std::min<int>(256 * periods, 4096 - *pushStrength); // 256 per period, up to full strength
    pushBuzz(index, x, y, z);
    pushStrengthStep = 256;
    for (int axis = 0; axis < 3; ++axis)
        pushed[axis] += pendingPush[axis];
}

namespace BuzzActor
{
    const uint8_t* actor;
    const int16_t* paused;
    const int16_t* transition;
    const int16_t* transitionTimer;
    void (__cdecl* setSkewPhase)(int);
    uint8_t buzzState[160];
    bool gameplayUpdate, haveState;

    bool InGameplay()
    {
        // Level entry and respawn start the timer at 90; ordinary gameplay input resumes at 60.
        return *demoMode == 0 && *paused == 0 && *transition == 0 && *transitionTimer >= 0 && *transitionTimer <= 60;
    }

    void __cdecl UpdateGameInput()
    {
        gameplayUpdate = InGameplay();
        if (haveState && gameplayUpdate && std::memcmp(buzzState, actor, sizeof(buzzState)) != 0)
            Slide::checkedUntil = GetTickCount64() + 180000;
        haveState = false;
        Controller::updateGameInput();
    }

    void __cdecl SetSkewPhase(int phase)
    {
        // Pause and modal renders have no gameplay input call to pair with this render tail.
        haveState = gameplayUpdate && InGameplay();
        gameplayUpdate = false;
        if (haveState)
            std::memcpy(buzzState, actor, sizeof(buzzState));
        setSkewPhase(phase);
    }
}

void UpdateElapsedMicroseconds() {
    QueryPerformanceCounter(&CurrentTime);
    ElapsedMicroseconds.QuadPart = std::min<LONGLONG>(CurrentTime.QuadPart - PreviousTime.QuadPart, Frequency.QuadPart);
    ElapsedMicroseconds.QuadPart *= 1000000;
    ElapsedMicroseconds.QuadPart /= Frequency.QuadPart;
}

int __cdecl DoFrameDelay(int a1) {
    timeBeginPeriod(tc.wPeriodMin);

    const LONGLONG lag = CurrentTime.QuadPart - PreviousTime.QuadPart; // how far the previous call ended behind schedule; read before either timestamp changes
    if (PreviousTime.QuadPart == 0)
        QueryPerformanceCounter(&PreviousTime); // initialise

    UpdateElapsedMicroseconds();

    framerateFactor = (int)ElapsedMicroseconds.QuadPart / 16667; // ticks since the frame's scheduled start
    // Demo mode needs 30fps maximum
    if (*demoMode && framerateFactor < 2)
        framerateFactor = 2;

    framerateFactor = std::clamp(framerateFactor, 1, 3);
    *speedMultiplier = framerateFactor;

    sleepTime = 0;
    // Loop until next frame due
    while (ElapsedMicroseconds.QuadPart < 16667 * framerateFactor) {
        sleepTime = (16949 * framerateFactor - (uint32_t)ElapsedMicroseconds.QuadPart) / 1000; // calculate sleep time, 16949 µs = 59 fps (to limit frame drops)
        sleepTime = ((sleepTime / tc.wPeriodMin) * tc.wPeriodMin) - tc.wPeriodMin; // truncate to multiple of period
        if (sleepTime > 0)
            Sleep(sleepTime); // sleep to avoid wasted CPU
        UpdateElapsedMicroseconds();
    }

    PreviousTime.QuadPart += (16667 * framerateFactor * Frequency.QuadPart + 999999) / 1000000; // scheduled start of the next frame, rounded up to a counter unit
    if (ElapsedMicroseconds.QuadPart >= 16667 * (framerateFactor + 1))
        PreviousTime.QuadPart = CurrentTime.QuadPart - lag; // a tick or more behind: restart the schedule, keeping only the previous call's lag
    timeEndPeriod(tc.wPeriodMin);
    return (int)(PreviousTime.QuadPart / 1000);
}

void Display::ApplyWidescreen(uint32_t renderWidth, uint32_t renderHeight)
{
    const float aspect = float(renderWidth) / float(renderHeight);
    const float cameraAspect = 1.0f / aspect;
    auto pattern = hook::pattern("C7 40 44 00 00 40 3F"); //4CE08F
    injector::WriteMemory(pattern.get_first(3), cameraAspect, true); // mov [eax+44h], height/width

    // Match the tile width, scroll per turn and vertical pitch on a 4:3 screen of the same height.
    Sky::narrowing = (4.0f / 3.0f) / aspect;
    Sky::scroll = 4.0f * (float)M_PI / 3.0f * Sky::narrowing;
    pattern = hook::pattern("D8 35 ? ? ? ? 8B 10 83 C4 18"); //48F295
    Sky::imageWidth = *pattern.get_first<float*>(2);
    injector::WriteMemory(pattern.get_first(2), &Sky::tileDivisor, true); // fdiv [imageWidth]
    pattern = hook::pattern("D8 0D ? ? ? ? D9 1D ? ? ? ? D9 05 ? ? ? ? D8 05"); //48F323
    injector::WriteMemory(pattern.get_first(2), &Sky::scroll, true); // fmul [4 pi / 3]
    pattern = hook::pattern("D9 42 44 D8 0D ? ? ? ? D8 3D ? ? ? ? DB 05"); //48F3B4
    injector::WriteMemory<uint16_t>(pattern.get_first(0), 0x05D9, true); // fld [camera aspect]; fmul [3 / (4 pi)] -> fld [pitchDivisor]
    injector::WriteMemory(pattern.get_first(2), &Sky::pitchDivisor, true);
    injector::MakeNOP(pattern.get_first(6), 3);
    pattern = hook::pattern("50 51 E8 ? ? ? ? 6A 00 E8 ? ? ? ? 6A 01 E8"); //441250
    Sky::update = injector::MakeCALL(pattern.get_first(2), Sky::Update).get();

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

DWORD WINAPI Init(LPVOID bDelay)
{
    /* INITIALISE */
    auto pattern = hook::pattern("03 D1 2B D7 85 D2 7E 09 52 E8 ? ? ? ?"); //4909B5

    if (pattern.count_hint(1).empty() && !bDelay)
    {
        CreateThread(0, 0, (LPTHREAD_START_ROUTINE)&Init, (LPVOID)true, 0, NULL);
        return 0;
    }

    if (bDelay)
        while (pattern.clear().count_hint(1).empty()) { Sleep(0); };

    CIniReader iniReader("ToyStory2Fix.ini");
    constexpr char* INI_KEY = "ToyStory2Fix";

    pattern = hook::pattern("8B 0D ? ? ? ? 2B F1 3B"); //4011DF
    speedMultiplier = *pattern.get_first<uint32_t*>(2);
    pattern = hook::pattern("8A 0D ? ? ? ? 53 02 C8 33 DB 32 D2 80 F9 02"); //4A2965
    tickParity = *pattern.get_first<const uint8_t*>(2);

    pattern = hook::pattern("FF 15 ? ? ? ? 2B 05 ? ? ? ? 50 E8 ? ? ? ? 83 C4 04"); //47F00E
    Slide::startTime = *pattern.get_first<const uint32_t*>(8);
    pattern = hook::pattern("D1 F8 50 6A 10 56 6A 1A E8"); //4A0758
    Slide::leftSlideOperand = pattern.get_first<int8_t>(7);
    // Run's pause check ends immediately before the call to MainLoop.
    auto pauseCheck = hook::pattern("66 39 ? ? ? ? ? 75 07"); //49DC6B
    // MainLoop loads DX and compares the demo mode in ESI with 2. The saved registers vary by release.
    auto mainLoop = hook::pattern("66 8B 15 ? ? ? ? 5? ? ? ? ? ? ? ? 83 FE 02"); //49DFE0
    if (pauseCheck.size() == 1 && mainLoop.size() == 1) {
        auto call = pauseCheck.get_first<uint8_t>(9);
        Slide::mainLoopOffset = injector::GetRelativeOffset(mainLoop.get_first(), call + 5);
        Slide::mainLoopCall = call;
    }
    // EnterLevel starts with visibility already set. Re-arm at its loading screen's no-op call.
    pattern = hook::pattern("E8 ? ? ? ? E8 ? ? ? ? 3B F3 75 A9 8B 74 24 14 56 E8 ? ? ? ? A1 ? ? ? ? 8B 0D"); //4147D3
    demoMode = *pattern.get_first<const int32_t*>(25);
    injector::MakeCALL(pattern.get_first(0), +[] { Slide::leftSlideVisible = Slide::rightSlideVisible = false; });
    pattern = hook::pattern("6A 02 E8 ? ? ? ? 83 C4 04 85 C0 0F 8F E7 00 00 00"); //4A06FE
    auto tickSlideCall = pattern.get_first(2);
    Slide::tickSlide = injector::GetBranchDestination(tickSlideCall, false).get();
    injector::MakeCALL(tickSlideCall, Slide::TickLeftSlide);
    pattern = hook::pattern("05 E0 00 00 00 2B CE 6A 0F 50 51"); //4A0942
    Slide::rightSlideOperand = pattern.get_first<int32_t>(1);
    pattern = hook::pattern("6A 04 8B F5 E8 ? ? ? ? 83 C4 04 89 44 24 18 85 C0 0F 8F"); //4A08E7
    injector::MakeCALL(pattern.get_first(4), Slide::TickRightSlide);

    // EnterLevel passes Buzz to its initializer and clears the transition, timer and pause words.
    pattern = hook::pattern("56 68 ? ? ? ? 66 89 1D ? ? ? ? 66 89 1D ? ? ? ? 66 89 1D"); //41484B
    BuzzActor::actor = *pattern.get_first<const uint8_t*>(2);
    BuzzActor::transition = *pattern.get_first<const int16_t*>(9);
    BuzzActor::transitionTimer = *pattern.get_first<const int16_t*>(16);
    BuzzActor::paused = *pattern.get_first<const int16_t*>(23);
    // Demo playback writes recorded input and skips the native input call.
    pattern = hook::pattern("75 09 66 89 15 ? ? ? ? EB 05 E8"); //49E0F8
    auto updateGameInputCall = pattern.get_first(11);
    Controller::updateGameInput = injector::GetBranchDestination(updateGameInputCall, false).get();
    injector::MakeCALL(updateGameInputCall, BuzzActor::UpdateGameInput);
    pattern = hook::pattern("03 D0 52 E8 ? ? ? ? 83 C4 0C 5F 5E 5D 5B 81 C4 88 00 00 00 C3"); //441931
    auto setSkewPhaseCall = pattern.get_first(3);
    BuzzActor::setSkewPhase = injector::GetBranchDestination(setSkewPhaseCall, false).get();
    injector::MakeCALL(setSkewPhaseCall, BuzzActor::SetSkewPhase);

    if (iniReader.ReadBoolean(INI_KEY, "FixFramerate", true)) {
        timeGetDevCaps(&tc, sizeof(tc));
        QueryPerformanceFrequency(&Frequency);

        pattern = hook::pattern("C7 05 ? ? ? ? 00 00 00 00 E8 ? ? ? ? E8 ? ? ? ? 33"); //49BBD8
        injector::MakeCALL(pattern.get_first(10), DoFrameDelay);
        pattern = hook::pattern("83 C4 08 6A 01 E8 ? ? ? ?"); //441906
        injector::MakeCALL(pattern.get_first(5), DoFrameDelay);
        pattern = hook::pattern("6A 00 E8 ? ? ? ? 6A 01 E8 ? ? ? ? 83"); //4419F4
        injector::MakeCALL(pattern.get_first(2), DoFrameDelay);
    }


    /* Allow 32-bit modes regardless of registry settings - thanks hdc0 */
    // Always on: automatic device selection needs the desktop's 32-bit modes enumerated
    pattern = hook::pattern("74 0B 5E 5D B8 01 00 00 00"); //4ACA44
    injector::WriteMemory<uint8_t>(pattern.get_first(0), '\xEB', true);

    /* Skip the graphics picker and select a device automatically */
    pattern = hook::pattern("A1 ? ? ? ? B9 ? ? ? ? 85 C0 74 10 8D 88 80 03 00 00"); //4AC6FD
    Display::drivers = *pattern.get_first<Display::Driver**>(1);
    pattern = hook::pattern("8B 0D ? ? ? ? 85 C9 75 06 B8 01 00 00 81"); //4ACFC0
    Display::selectedDriver = *pattern.get_first<Display::Driver**>(2);
    pattern = hook::pattern("E8 ? ? ? ? 8D 44 24 00 8D 4C 24 04 50 51 E8"); //412B9B
    injector::MakeCALL(pattern.get_first(0), Display::SelectDevice);

    /* Render at a fixed size into a borderless fullscreen or resizable window */
    Display::widescreen = iniReader.ReadBoolean(INI_KEY, "Widescreen", true);
    Display::originalActivationRange = iniReader.ReadBoolean(INI_KEY, "OriginalActivationRange", true);
    Display::fullscreen = iniReader.ReadBoolean(INI_KEY, "Fullscreen", true);
    Display::width = iniReader.ReadInteger(INI_KEY, "ResolutionWidth", 0); // "auto" reads as 0
    Display::height = iniReader.ReadInteger(INI_KEY, "ResolutionHeight", 0);
    int argc;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc); // --fullscreen, --windowed, -w N, -h N override the INI
    for (int i = 1; i < argc; i++) {
        if (!_wcsicmp(argv[i], L"--fullscreen")) Display::fullscreen = true;
        else if (!_wcsicmp(argv[i], L"--windowed")) Display::fullscreen = false;
        else if (!_wcsicmp(argv[i], L"-w") && i + 1 < argc) Display::width = _wtoi(argv[++i]);
        else if (!_wcsicmp(argv[i], L"-h") && i + 1 < argc) Display::height = _wtoi(argv[++i]);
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
    injector::MakeCALL(pattern.get_first(1), Display::SetSourceRect);
    pattern = hook::pattern("8B 44 24 14 50 51 E8 ? ? ? ? 83 C4 14 85 C0"); //412CC6
    Display::initDisplay = injector::MakeCALL(pattern.get_first(6), Display::InitDisplay).get();
    pattern = hook::pattern("8B 0D ? ? ? ? E9 ? ? ? ? 90 90 90 90 90 8B 0D ? ? ? ? E9"); //4ABD30
    Display::context = *pattern.get_first<uint8_t**>(2);
    if (!Display::fullscreen) {
        pattern = hook::pattern("8B 35 ? ? ? ? 6A 00 FF D6 85 C0 7C 08 6A 00 FF D6 85 C0 7D F8"); //412E49
        injector::WriteMemory<uint16_t>(pattern.get_first(0), 0x14EB, true); // jmp over the ShowCursor(FALSE) loop: windowed mode keeps the cursor
    }
    pattern = hook::pattern("8D 44 24 0C 57 50 C7 44 24 14 7C 00 00 00 E8 ? ? ? ? 8B 4C 24 38"); //4BCE06
    injector::MakeCALL(pattern.get_first(14), Display::DescribePrimary); // primary Lock -> GetSurfaceDesc
    pattern = hook::pattern("E8 ? ? ? ? 8B 0D ? ? ? ? 8B 15 ? ? ? ? 89 2D ? ? ? ? 89 35 ? ? ? ? 89 3D"); //4BCEAF
    injector::MakeNOP(pattern.get_first(0), 5); // the matching Unlock

    /* Fix "Unable to enumerate a suitable device - thanks hdc0 */
    if (iniReader.ReadBoolean(INI_KEY, "IgnoreVRAM", true)) {
        pattern = hook::pattern("74 44 8B 8A 50 01 00 00 8B 91 64 03 00 00"); //4ACAC2
        injector::WriteMemory<uint8_t>(pattern.get_first(0), '\xEB', true);
    }

    /* Allow copyright/ESRB screen to be skipped immediately */
    if (iniReader.ReadBoolean(INI_KEY, "SkipSplash", true)) {
        pattern = hook::pattern("66 8B 3D ? ? ? ? 83 C4 1C"); //438586
        struct CopyrightHook
        {
            void operator()(injector::reg_pack& regs)
            {
                _asm mov di, 1
            }

        }; injector::MakeInline<CopyrightHook>(pattern.get_first(0), pattern.get_first(7));
    }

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
    // The texture and Zurg routines run from the ASI's own memory: the game's .text padding is not free in every release (the Polish one keeps translation code there)
    if (iniReader.ReadBoolean(INI_KEY, "TextureFix", true)) {
        static char textureFix[] = {0x8B, 0xD1,
                             0xC1, 0xE9, 0x02,
                             0x56,
                             0x51,
                             0xD9, 0x46, 0x14,
                             0xC7, 0x46, 0x14, 0x00, 0x00, 0x80, 0xB7,
                             0xD8, 0x46, 0x14,
                             0xD9, 0x5E, 0x14,
                             0xD9, 0x46, 0x1C,
                             0xC7, 0x46, 0x1C, 0x00, 0x00, 0x80, 0x37,
                             0xD8, 0x46, 0x1C,
                             0xD9, 0x5E, 0x1C,
                             0xD9, 0x46, 0x20,
                             0xC7, 0x46, 0x20, 0x00, 0x00, 0x80, 0x37,
                             0xD8, 0x46, 0x20,
                             0xD9, 0x5E, 0x20,
                             0x83, 0xC6, 0x24,
                             0x83, 0xE9, 0x09,
                             0x75, 0xC8,
                             0x59,
                             0x5E,
                             0xC3};
        injector::ProtectMemory(textureFix, sizeof(textureFix), PAGE_EXECUTE_READWRITE);

        auto textureJump = hook::pattern("8B D1 C1 E9 02 F3 A5 8B CA EB AB"); //4B300E
        injector::MakeCALL(textureJump.get_first(0), textureFix);
    }

    /* Fix broken disk launcher at 60 FPS */
    if (iniReader.ReadBoolean(INI_KEY, "DiskFix", true)) {
        pattern = hook::pattern("A1 ?? ?? ?? ?? 0F AF C1 99 F7 7C 24 18"); //411099
        static auto frameDelta = *pattern.get_first<const uint32_t*>(1);
        pattern = hook::pattern("89 44 24 18 C7 44 24 14 06 00 00 00"); //411068
        struct DiskYawDivisor
        {
            void operator()(injector::reg_pack& regs)
            {
                *reinterpret_cast<uint32_t*>(regs.esp + 0x18) = regs.eax - 2 + *frameDelta;
                *reinterpret_cast<uint32_t*>(regs.esp + 0x14) = 6; // disk movement scale
            }
        };
        injector::MakeInline<DiskYawDivisor>(pattern.get_first(0), pattern.get_first(12));
    }

    /* Fix fast Zurg and other flying enemies at 60 FPS */
    if (iniReader.ReadBoolean(INI_KEY, "ZurgFix", true)) {
        auto zurgXJump = hook::pattern("C1 FB 04 2B CB 8B 5C 24 24 89 0E"); //407F8E
        static char zurgXFix[] = {0x0F, 0xAF, 0x1D, *zurgXJump.get_first<char>(0x88), *zurgXJump.get_first<char>(0x89), *zurgXJump.get_first<char>(0x8A), *zurgXJump.get_first<char>(0x8B),
                           0xC1, 0xFB, 0x05,
                           0x29, 0xD9,
                           0xC3,
                           0x90};

        auto zurgZJump = hook::pattern("C1 FA 04 2B CA 89 4E 08 0F BF 46 0E"); //407FB0
        static char zurgZFix[] = {0x0F, 0xAF, 0x15, *zurgXJump.get_first<char>(0x88), *zurgXJump.get_first<char>(0x89), *zurgXJump.get_first<char>(0x8A), *zurgXJump.get_first<char>(0x8B),
                           0xC1, 0xFA, 0x05,
                           0x29, 0xD1,
                           0xC3,
                           0x90};

        injector::ProtectMemory(zurgXFix, sizeof(zurgXFix), PAGE_EXECUTE_READWRITE);
        injector::ProtectMemory(zurgZFix, sizeof(zurgZFix), PAGE_EXECUTE_READWRITE);
        injector::MakeCALL(zurgXJump.get_first(0), zurgXFix);
        injector::MakeCALL(zurgZJump.get_first(0), zurgZFix);
    }

    /* Fix fast conveyor belts at 60 FPS */
    if (iniReader.ReadBoolean(INI_KEY, "ConveyorFix", true)) {
        pattern = hook::pattern("83 3D ? ? ? ? 20 75 10 68 00 04 00 00 53 53 53 E8"); //42CED7
        for (int call : {0x11, 0x2A, 0x43, 0x60, 0x79}) // one call per belt direction
            pushBuzz = injector::MakeCALL(pattern.get_first(call), PushBuzz).get();
    }

    /* Fix strong fan pushes at 60 FPS */
    if (iniReader.ReadBoolean(INI_KEY, "FanFix", true)) {
        pattern = hook::pattern("99 F7 F9 C1 E6 05 2B C6 50 6A 00 E8"); //42CCE4
        pushBuzz = injector::MakeCALL(pattern.get_first(11), PushBuzz).get(); // Airport Infiltration
        pattern = hook::pattern("99 F7 FF C1 E1 05 2B C8 51 6A 00 E8"); //426F1A
        pushBuzz = injector::MakeCALL(pattern.get_first(11), PushBuzz).get(); // Elevator Hop

        // The game steps the fan strength by 2 per update between 0 and 128. Step it by the update's ticks, within the same limits.
        pattern = hook::pattern("3B CB 7E 16 83 E9 02 EB 0B 81 F9 80 00 00 00 7D 09 83 C1 02 89 0D"); //42CB16
        char airportStep[] = {0x2B, 0xCA, 0x79, 0x10, 0x33, 0xC9, 0xEB, 0x0C, 0x90, // falling: sub ecx, edx (ticks); jns store; xor ecx, ecx; jmp store; nop
                              0x03, 0xCA, 0x83, 0xF9, 0x7F, 0x7E, 0x04, 0xB1, 0x80, 0x90, 0x90}; // rising: add ecx, edx; cmp ecx, 127; jle store; mov cl, 128; nop; nop
        injector::WriteMemoryRaw(pattern.get_first(0), airportStep, sizeof(airportStep), true);
        pattern = hook::pattern("85 C0 7E 14 83 E8 02 EB 0A 3D 80 00 00 00 7D 08 83 C0 02 A3"); //426583
        char elevatorHopStep[] = {0x2B, 0xC1, 0x79, 0x0F, 0x33, 0xC0, 0xEB, 0x0B, 0x90, // falling: sub eax, ecx (ticks); jns store; xor eax, eax; jmp store; nop
                                  0x03, 0xC1, 0x83, 0xF8, 0x7F, 0x7E, 0x03, 0xB0, 0x80, 0x90}; // rising: add eax, ecx; cmp eax, 127; jle store; mov al, 128; nop
        injector::WriteMemoryRaw(pattern.get_first(0), elevatorHopStep, sizeof(elevatorHopStep), true);
    }

    if (pushBuzz) { // a push goes through PushBuzz
        // Buzz's collision step halves the pending push when it splits an update into two passes (his own movement above 2048 units) and drops it when its search,
        // which widens with that movement, finds no geometry. Scale the recorded push by the update's ticks over two, halved as in a two-tick update, and search at least as far.
        pattern = hook::pattern("66 01 81 ? ? ? ? 8B C6 0F AF C3"); //48B707
        pendingPush = *pattern.get_first<int16_t*>(3);
        struct TwoTickPush
        {
            void operator()(injector::reg_pack& regs)
            {
                regs.ebp = regs.esi + regs.eax + 0x1880; // replaced instruction: half-width of the search
                const int ticks = *speedMultiplier;
                if (ticks != 2 && (pushed[0] || pushed[1] || pushed[2])) {
                    const int length = regs.esi; // of Buzz's own movement in this pass
                    const int passes = *reinterpret_cast<int*>(regs.esp + 0x8C) ? 2 : 1; // 2 in a split update
                    const int twoTickPasses = length * passes * 2 / ticks > 2048 ? 2 : 1; // passes of his movement in two ticks
                    const int ratio = 2 * passes / twoTickPasses; // passes over twoTickPasses, in halves: 1, 2 or 4
                    for (int axis = 0; axis < 3; ++axis)
                        pendingPush[axis] += pushed[axis] * ticks * ratio / 4 - pushed[axis]; // ticks / 2 of it, times passes over twoTickPasses
                    regs.ebp += std::max<int>(0, length * ratio / ticks - length); // search as far as a pass of two ticks, if that is further
                }
                pushed[0] = pushed[1] = pushed[2] = 0;
            }
        };
        pattern = hook::pattern("8D AC 06 80 18 00 00 8B 84 24 88 00 00 00"); //4848DE
        injector::MakeInline<TwoTickPush>(pattern.get_first(0), pattern.get_first(7));

        // The game raises the push strength by 256 per push, which fits an update of two ticks. Let it read the step, which PushBuzz sets for its push.
        pattern = hook::pattern("81 C6 00 01 00 00 89 35"); //48B6EA
        pushStrength = *pattern.get_first<const int*>(8);
        injector::WriteMemory<uint16_t>(pattern.get_first(0), 0x3503, true); // add esi, 256 -> add esi, [pushStrengthStep]
        injector::WriteMemory(pattern.get_first(2), &pushStrengthStep, true);
    }

    /* Fix coins dropped by enemies bouncing low and disappearing early at 60 FPS */
    if (iniReader.ReadBoolean(INI_KEY, "EnemyCoinFix", true)) {
        pattern = hook::pattern("C1 E0 05 03 C2 3B C1 0F 8E A1 0C 00 00"); //4119EF
        coinFloorTest = pattern.get_first(5);
        injector::MakeJMP(pattern.get_first(0), CoinFloorTest); // replaces shl eax, 5; add eax, edx
        pattern = hook::pattern("3D 00 01 00 00 7D 06 66 C7 46 24 00 00"); //411A35
        injector::WriteMemory<uint8_t>(pattern.get_first(5), 0xEB, true); // jge -> jmp: a slow rebound does not end the coin (updates of changing length can cause one)
    }

    if (iniReader.ReadBoolean(INI_KEY, "GhostTokenFix", true)) {
        pattern = hook::pattern("68 B4 00 00 00 50 C7 86 ? ? ? ? 84 00 00 00 E8"); //4A0E06
        static auto spawnTimers = *pattern.get_first<int32_t*>(8);
        pattern = hook::pattern("56 E8 ? ? ? ? 83 C4 20 E8 ? ? ? ? A1 ? ? ? ? 33 C9 33 D2"); //4149B7
        static void (__cdecl* initLevel)(int);
        initLevel = injector::MakeCALL(pattern.get_first(1), +[](int level) {
            // The five 16-byte token slots keep their reveal timers across level loads.
            for (int slot = 0; slot < 5; ++slot)
                spawnTimers[slot * 4] = 0;
            initLevel(level);
        }).get();
    }

    /* Reset the Airport Infiltration fan cycle on each level load */
    if (iniReader.ReadBoolean(INI_KEY, "ConsistentAiportFans", true)) {
        pattern = hook::pattern("8B 0D ? ? ? ? 8D 04 52 8D 04 41 8B 0D ? ? ? ? 25 FF 0F 00 00 3D 00 08 00 00 A3 ? ? ? ?"); //42CAF3
        auto fanPhase = *pattern.get_first<int32_t*>(2);
        auto fanSpeed = *pattern.get_first<int32_t*>(14);

        // Reuse two unused scalar stores in the level initializer
        pattern = hook::pattern("C7 05 ? ? ? ? 00 FE FF FF C7 05 ? ? ? ? 00 02 00 00"); //42C98E
        injector::WriteMemory(pattern.get_first(2), fanPhase, true);
        injector::WriteMemory<int32_t>(pattern.get_first(6), 0, true);
        injector::WriteMemory(pattern.get_first(12), fanSpeed, true);
        injector::WriteMemory<int32_t>(pattern.get_first(16), 0, true);
    }

    /* Replay the Tarmac helicopter cutscene on each level visit */
    if (iniReader.ReadBoolean(INI_KEY, "TarmacCutsceneFix", true)) {
        pattern = hook::pattern("A1 ? ? ? ? 3B C3 0F 8C ? ? ? ? 75 ? 8D 4C 24 28 51 6A 74 E8 ? ? ? ? 6A 20 8D 54 24 34 68 2C 01 00 00 52 E8 ? ? ? ?"); //42E899
        auto helicopterTimer = *pattern.get_first<int32_t*>(1);

        // Use the unused rotation-component zero store to reset the timer on level load
        pattern = hook::pattern("89 35 ? ? ? ? D1 F8 A3 ? ? ? ? A3 ? ? ? ? 89 35 ? ? ? ? 89 35 ? ? ? ? E8 ? ? ? ? 83 C4 38"); //42E6BC
        injector::WriteMemory(pattern.get_first(2), helicopterTimer, true);
    }

    /* Make first-person Up look up and Down look down */
    if (iniReader.ReadBoolean(INI_KEY, "UninvertCamera", true)) {
        pattern = hook::pattern("C7 05 ? ? ? ? 00 00 00 00 8B 6C 24 48 8B C3 0F AF C6"); //403FB3
        injector::WriteMemory<uint16_t>(pattern.get_first(0), 0x2583, true); // mov dword [x], 0 -> and dword [x], 0 (3 bytes shorter)
        injector::WriteMemory<uint32_t>(pattern.get_first(6), 0x90DFF700, true); // imm8 0; neg edi (manual pitch delta); nop
    }

    /* Better controller support */
    bool enhancedController = iniReader.ReadBoolean(INI_KEY, "EnhancedControllerSupport", true);
    if (enhancedController) {
        pattern = hook::pattern("66 8B 3D ? ? ? ? BB C0 2B 00 00"); //414C6E
        Controller::actions = *pattern.get_first<uint16_t*>(3);
        pattern = hook::pattern("B9 ? ? ? ? 8B 31 81 FE 00 04 00 00 7C 15"); //414C91
        Controller::bindings = *pattern.get_first<Controller::Binding*>(1);
        pattern = hook::pattern("A3 ? ? ? ? 89 0D ? ? ? ? 66 89 3D ? ? ? ? 5F 5E 5D 5B C3"); //414DF4
        Controller::movement = *pattern.get_first<int32_t*>(1);
        pattern = hook::pattern("68 ? ? ? ? 6A 50 50 8B 08 FF 51 24"); //414C47
        injector::MakeCALL(pattern.get_first(8), Controller::ReadJoystick); // replaces mov ecx,[eax]; call [ecx+24h] (GetDeviceState)

        // Apply controller defaults after the optional Toy299.sav load (the original call is a no-op)
        pattern = hook::pattern("E8 ? ? ? ? E8 ? ? ? ? E8 ? ? ? ? 5E 5D 5B 81 C4 04 02 00 00 C3"); //48E96F
        injector::MakeCALL(pattern.get_first(5), Controller::ApplyProfileDefaults);

        pattern = hook::pattern("E8 ? ? ? ? 8B F0 83 FE FF 0F 84"); //49C923
        Controller::capture = injector::MakeCALL(pattern.get_first(0), Controller::Capture).get();
        pattern = hook::pattern("50 E8 ? ? ? ? 8B ? 24 18 8B F8 A1"); //49C4EF
        Controller::bindingName = injector::MakeCALL(pattern.get_first(1), Controller::BindingName).get();

        // Rebinding replaces only the selected action's key, so several actions can share a key or button
        pattern = hook::pattern("? E8 ? ? ? ? 56 E8 ? ? ? ? 8B ? ? ? ? ? C7 05"); //49C9B5
        injector::MakeNOP(pattern.get_first(7), 5); // call that removed the key from every binding

        // Operate the controls menu with the controller
        pattern = hook::pattern("89 15 ? ? ? ? 7D 0D BA 80 00 00 00"); //414DA7
        Controller::directions = *pattern.get_first<uint32_t*>(2);
        pattern = hook::pattern("3B E8 75 09 E8 ? ? ? ? 89 44 24 ?"); //43777E
        Controller::configure = injector::MakeCALL(pattern.get_first(4), Controller::Configure).get();
        uintptr_t configure = (uintptr_t)Controller::configure; //49C420
        hook::range_pattern(configure, configure + 0x600, "E8 ? ? ? ? 83 C4 04 84 C0").for_each_result([](const hook::pattern_match& match) {
            Controller::keyPressed = injector::MakeCALL(match.get<void>(), Controller::KeyPressed).get(); // the menu's five key checks
        });
        pattern = hook::pattern("75 ? 68 ? ? ? ? 68 ? 00 00 00 68 A0 00 00 00 E8 ? ? ? ? 68 00 06 00 00 6A 01 53 68 ? ? ? ? 68 ? 00 00 00"); //49C6D6
        injector::WriteMemory(pattern.get_first(3), "ABto select, jump to change", true); // AB are the game's arrow glyphs
        injector::WriteMemory(pattern.get_first(31), "menu to accept, esc to cancel", true);
    }

    bool specialPauseMenu = iniReader.ReadBoolean(INI_KEY, "CancelOpensSpecialPauseMenu", false);
    if (specialPauseMenu) {
        pattern = hook::pattern("83 C4 08 E8 ? ? ? ? 5F 5E 5D 5B 83 C4 20 C3"); //49E5FC
        auto menu = injector::MakeCALL(pattern.get_first(3), Controller::SpecialPauseMenu); //49F4B0
        Controller::pauseMenu = menu.get();
        Controller::pauseActions = injector::ReadMemory<uint16_t*>(menu + 3); // mov ax,[current]
        Controller::previousPauseActions = injector::ReadMemory<uint16_t*>(menu + 28); // test [previous],bl
        Controller::pausePage = injector::ReadMemory<uint16_t*>(menu + 0x39); // mov word ptr [page],4
    } else if (enhancedController) {
        // Cancel on the pause menu's main page selects continue
        pattern = hook::pattern("3B CE 74 09 66 89 35 ? ? ? ? EB 05 66 3B D6 75 46"); //49F96C
        Controller::pauseSelection = *pattern.get_first<uint16_t*>(7);
        pattern = hook::pattern("3B CE 0F 85 ? ? ? ? 66 3B D6 75 46"); //49F5EC
        injector::MakeInline<Controller::PauseCancel>(pattern.get_first(0), pattern.get_first(8)); // cmp ecx,esi; jne (do nothing)
    }

    return 0;
}


BOOL APIENTRY DllMain(HMODULE /*hModule*/, DWORD reason, LPVOID /*lpReserved*/)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        Init(NULL);
    }
    return TRUE;
}

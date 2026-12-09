#include "stdafx.h"
#include "Features.h"
#include "Game.h"
#include <algorithm>
#include <cstring>
#include <mmsystem.h>
#include <string>
#include <unknwn.h>

uint32_t* Game::speedMultiplier;

namespace
{
    TIMECAPS tc;
    LARGE_INTEGER Frequency;
    LARGE_INTEGER PreviousTime, CurrentTime, ElapsedMicroseconds;
    int sleepTime;
    int framerateFactor;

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
        if (*Game::demoMode && framerateFactor < 2)
            framerateFactor = 2;

        framerateFactor = std::clamp(framerateFactor, 1, 3);
        *Game::speedMultiplier = framerateFactor;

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

    // The startup CPU benchmark divides can divide by zero on modern fast CPUs, so we patch it to avoid that.
    pattern = hook::pattern("B9 0A 00 00 00 F7 F9 A3 ? ? ? ? B8 C0 DA 00 00 99 F7 3D"); //47F053
    if (pattern.size() == 1) {
        static auto averageTime = *pattern.get_first<uint32_t*>(8);
        struct StoreBenchmarkAverage {
            void operator()(injector::reg_pack& regs) { *averageTime = regs.eax ? regs.eax : 1; }
        };
        injector::MakeInline<StoreBenchmarkAverage>(pattern.get_first(7));
    }

    /* Fix some of the game's memory leaks on that occur during level loading */
    // Each sound effect's file is copied into a sound buffer and its format and sample blocks are never freed, so free them when the next one loads.
    pattern = hook::pattern("68 ? ? ? ? 68 ? ? ? ? 68 ? ? ? ? 8D 4C 24 30 68 ? ? ? ? 51 E8"); //47E689
    if (pattern.size() == 1) {
        static MMRESULT (__cdecl* loadWave)(char*, int*, int*, HGLOBAL*, HGLOBAL*);
        loadWave = injector::MakeCALL(pattern.get_first(25), +[](char* file, int* size, int* unused, HGLOBAL* format, HGLOBAL* samples) {
            static HGLOBAL loaded[2]; // the previous sound's blocks
            if (loaded[0]) GlobalFree(loaded[0]);
            if (loaded[1]) GlobalFree(loaded[1]);
            const MMRESULT result = loadWave(file, size, unused, format, samples);
            loaded[0] = *format;
            loaded[1] = *samples;
            return result;
        }).get();
    }

    // The level select loads its sounds over the first common ones and leaves their buffers allocated, so release a sound's six buffers before it loads.
    pattern = hook::pattern("8D 5C 6D 00 52 C1 E3 03 8D BB ? ? ? ? 57 50 E8"); //47E6BD
    if (pattern.size() == 1) {
        static auto flagOffset = *pattern.get_first<int32_t>(0x72) - *pattern.get_first<int32_t>(10); // from a sound's buffer pointers to their loaded flags
        static int (__cdecl* createBuffer)(void*, IUnknown**, int);
        createBuffer = injector::MakeCALL(pattern.get_first(16), +[](void* directSound, IUnknown** buffers, int size) {
            const auto loaded = reinterpret_cast<int32_t*>(reinterpret_cast<char*>(buffers) + flagOffset);
            for (int i = 0; i < 6; ++i) {
                if (!buffers[i]) continue;
                buffers[i]->Release();
                buffers[i] = nullptr;
                loaded[i] = 0;
            }
            return createBuffer(directSound, buffers, size);
        }).get();
    }

    // Each scene load leaks the renderer's vertex buffers and scratch blocks, so call its unused release function during cleanup. Later regional releases already fixed this, so this doesn't do anything on those.
    pattern = hook::pattern("83 C4 04 3B C6 75 E5 E8 ? ? ? ? E8 ? ? ? ? E8 ? ? ? ? 89 35 ? ? ? ? 5E C3"); //4B3833
    auto releaseResources = hook::pattern("56 57 BE ? ? ? ? 33 FF 8D 46 F8 50 E8 ? ? ? ? 8B 06 83 C4 04 3B C7 74 09 50 E8"); //4B9A70
    if (pattern.size() == 1 && releaseResources.size() == 1)
        injector::MakeCALL(pattern.get_first(7), releaseResources.get_first(0));

    // A destroyed primitive's header array is never freed, so free it alongside its vertices. Later regional releases already fixed this, so this doesn't do anything on those.
    pattern = hook::pattern("7C E5 5B 8D 7E 14 57 E8 ? ? ? ? 57 E8 ? ? ? ? 56 E8 ? ? ? ? 83 C4 0C 5F 5E C3"); //4B3152
    if (pattern.size() == 1) {
        static void (__cdecl* freeVertices)(char*);
        freeVertices = injector::MakeCALL(pattern.get_first(13), +[](char* vertices) {
            freeVertices(vertices + 0x10); // the same call frees the header array, whose pointer lies 0x10 bytes after the vertices'
            freeVertices(vertices);
        }).get();
    }

    CIniReader iniReader("ToyStory2Fix.ini");
    const bool enemyCoinFix = iniReader.ReadBoolean(INI_KEY, "EnemyCoinFix", true);
    const bool specialPauseMenu = iniReader.ReadBoolean(INI_KEY, "CancelOpensSpecialPauseMenu", false);

    pattern = hook::pattern("8B 0D ? ? ? ? 2B F1 3B"); //4011DF
    Game::speedMultiplier = *pattern.get_first<uint32_t*>(2);

    GameplayFixes::Install(iniReader, enemyCoinFix);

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

    Display::Install(iniReader);
    Movement::Install(iniReader);
    Controller::Install(iniReader, specialPauseMenu);

    /* Use the folder of toy2.exe instead of the install paths in the registry */
    if (iniReader.ReadBoolean(INI_KEY, "BypassRegistry", true)) {
        pattern = hook::pattern("A0 ? ? ? ? C7 05 ? ? ? ? 01 00 00 00 3A C3 74 08 38 1D"); //4A64B8
        static auto path = *pattern.get_first<char*>(1);
        static auto cdPath = *pattern.get_first<char*>(21);
        injector::MakeCALL(pattern.get_first(0), +[] {
            // The game has read path and cdpath from the registry, or left them empty
            char exe[MAX_PATH];
            std::string folder(exe, GetModuleFileNameA(NULL, exe, MAX_PATH));
            folder.erase(folder.rfind('\\') + 1);
            strcpy(path, (folder + "data\\").c_str());
            for (auto cd : {"CD\\", "data\\CD\\", "", "data\\"}) { // first folder with validate.tta, else the registry's cdpath stays
                if (!(GetFileAttributesA((folder + cd + "validate.tta").c_str()) & FILE_ATTRIBUTE_DIRECTORY)) { // a file: the failure value has every bit set
                    strcpy(cdPath, (folder + cd).c_str());
                    break;
                }
            }
            return *path; // replaced instruction: mov al, [path]
        });
    }

    /* Open the main menu directly, without the copyright/ESRB screens, intro videos and title screen */
    if (iniReader.ReadBoolean(INI_KEY, "SkipSplash", true)) {
        pattern = hook::pattern("6A 0A E8 ? ? ? ? 53 55 89 35 ? ? ? ? E8 ? ? ? ? 83 C4 10 85 C0 75"); //49D9BD
        injector::MakeNOP(pattern.get_first(2), 5); // the call that shows the copyright and ESRB screens
        injector::MakeNOP(pattern.get_first(15), 5); // the call that plays the first intro video
        injector::WriteMemory<uint8_t>(pattern.get_first(25), 0xEB, true); // jne -> jmp: skip the other videos, as the game does after an interrupted video
        pattern = hook::pattern("83 F8 FF 57 BB 17 00 00 00 0F 84"); //437FBB
        injector::WriteMemory<uint16_t>(pattern.get_first(9), 0xE990, true); // je -> jmp: open the main menu instead of the title screen, as the game does on return from a submenu
    }

    /* Skip the cutscene videos */
    if (iniReader.ReadBoolean(INI_KEY, "SkipCutscenes", false)) {
        pattern = hook::pattern("A1 ? ? ? ? 85 C0 75 10 8B 54 24 0C 52 E8"); //49AC13
        injector::WriteMemory<uint8_t>(pattern.get_first(7), 0xEB, true); // jne -> jmp: return without playing the video, as the game does with its own switch that turns the videos off
    }

    /* Skip unnecessary waits and redundant loading */
    if (iniReader.ReadBoolean(INI_KEY, "ReduceLoads", true)) {
        // The binary NGN shape parser discards the ftell results on either side of its chunk dispatch.
        auto beforeShapeDispatch = hook::pattern("56 E8 D9 30 00 00 8B 44 24 1C 83 C4 14 83 F8 44"); //4CC9A9
        auto afterShapeDispatch = hook::pattern("56 E8 51 30 00 00 83 C4 04 85 FF 75 1A"); //4CCA31
        if (beforeShapeDispatch.size() == 1 && afterShapeDispatch.size() == 1) {
            injector::MakeNOP(beforeShapeDispatch.get_first(1), 5);
            injector::MakeNOP(afterShapeDispatch.get_first(1), 5);
        }

        pattern = hook::pattern("C7 00 00 00 00 00 33 FF E8 ? ? ? ? 83 C4 08 85 C0 0F 84 60 01 00 00 50 E8 ? ? ? ? 83 C4 04 68 00 00 01 00 57 56 FF 15"); //4A3F25
        if (pattern.size() == 1) {
            uint8_t skipWavProbe[] = {0x83, 0xC4, 0x08, 0xEB, 0x14}; // add esp, 8; jmp past fopen/fclose to the mmioOpenA arguments
            injector::WriteMemoryRaw(pattern.get_first(8), skipWavProbe, sizeof(skipWavProbe), true);
        }

        pattern = hook::pattern("3B C5 75 14 39 6C 24 1C 75 0E BB 18 00 00 00"); //43A0D5
        if (pattern.size() == 1) {
            for (int branch : {2, 8}) // jne -> jg: only a positive token or coin countdown needs the 120-tick delay
                injector::WriteMemory<uint8_t>(pattern.get_first(branch), 0x7F, true);
        }

        pattern = hook::pattern("74 0A 55 57 E8 ? ? ? ? 83 C4 08 53 56"); //49AB9F
        if (pattern.size() == 1)
            injector::WriteMemory<uint8_t>(pattern.get_first(1), 0x72, true); // no background card: jump past the wait to the video playback check
    }

    /* Start the game with the chosen music and sfx volume */
    int startupVolume = iniReader.ReadInteger(INI_KEY, "StartupVolume", -1);
    if (startupVolume >= 0 && startupVolume <= 10) { // the range of the game's volume sliders
        pattern = hook::pattern("6A 08 6A 08 66 89 ? ? ? ? ? 89 ? ? ? ? ? 66 89 ? ? ? ? ? 66 89 ? ? ? ? ? 66 C7 05 ? ? ? ? 17 00 C6 05 ? ? ? ? C0 C6 05 ? ? ? ? 08 C6 05 ? ? ? ? 08 E8"); //49D94B
        for (int immediate : {1, 3, 0x35, 0x3C}) // push 8; push 8 (the sfx and music volume to apply); mov [music slider], 8; mov [sfx slider], 8
            injector::WriteMemory(pattern.get_first(immediate), uint8_t(startupVolume), true);
    }

    if (enemyCoinFix || specialPauseMenu) {
        // RenderGame passes nine unwritten words to this setter. The portal flood reads only the matrix set from the camera.
        pattern = hook::pattern("8D 94 24 8C 00 00 00 52 E8 ? ? ? ? 57 56 E8"); //44126C
        injector::MakeNOP(pattern.get_first(8), 5); // keep the argument push for the caller's shared cleanup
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

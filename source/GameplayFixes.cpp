#include "Features.h"
#include "Game.h"
#include <cstring>
#include <mmsystem.h>

namespace Game
{
    const int32_t* demoMode;
    const uint8_t* buzz;
    const int16_t* transition;
    const int16_t* transitionTimer;
    void (__cdecl* updateGameInput)(); // derives gameplay input from the current actions
}

namespace
{
    using Game::speedMultiplier;

    void* spriteSheetTest;

    __declspec(naked) void InitSpriteLocals()
    {
        __asm {
            mov ax, [esp + 0Ch]             // sheet index
            push 0                          // four UV coordinates for a sprite without a texture handle
            push 0
            push 0
            push 0
            push 1                          // height and width divisors when the texture descriptor is missing
            push 1
            jmp dword ptr [spriteSheetTest]
        }
    }

    void* diskAngleSetup;

    __declspec(naked) void StoreDiskYawDivisor()
    {
        __asm {
            mov ecx, speedMultiplier        // the angle calculation discards ECX
            mov ecx, [ecx]
            lea ecx, [eax + ecx - 2]        // replace the two ticks in the game's divisor with this update's ticks
            mov [esp + 18h], ecx            // yaw divisor
            mov dword ptr [esp + 14h], 6    // movement scale
            jmp dword ptr [diskAngleSetup]
        }
    }

    void* coinFloorTest; // the game's floor test for an enemy's coin, from cmp eax, ecx on

    // The coin's bounce fits updates of two ticks: it rebounds from its floor with a speed that includes the gravity of both.
    // In updates of one tick, the first tick of each pair of the coin's life moves it one tick of gravity less and has no floor contact, so the second ends as an update of two ticks does.
    __declspec(naked) void CoinFloorTest()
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

    namespace BuzzActor
    {
        const int16_t* paused;
        void (__cdecl* setSkewPhase)(int);
        uint8_t buzzState[160];
        bool gameplayUpdate, haveState;

        bool InGameplay()
        {
            // Level entry and respawn start the timer at 90; ordinary gameplay input resumes at 60.
            return *Game::demoMode == 0 && *paused == 0 && *Game::transition == 0 && *Game::transitionTimer >= 0 && *Game::transitionTimer <= 60;
        }

        void __cdecl UpdateGameInput()
        {
            gameplayUpdate = InGameplay();
            if (haveState && gameplayUpdate && std::memcmp(buzzState, Game::buzz, sizeof(buzzState)) != 0)
                Slide::checkedUntil = GetTickCount64() + 180000;
            haveState = false;
            Game::updateGameInput();
        }

        void __cdecl SetSkewPhase(int phase)
        {
            // Pause and modal renders have no gameplay input call to pair with this render tail.
            haveState = gameplayUpdate && InGameplay();
            gameplayUpdate = false;
            if (haveState)
                std::memcpy(buzzState, Game::buzz, sizeof(buzzState));
            setSkewPhase(phase);
        }
    }
}

void GameplayFixes::Install(CIniReader& iniReader)
{
    auto pattern = hook::pattern("FF 15 ? ? ? ? 2B 05 ? ? ? ? 50 E8 ? ? ? ? 83 C4 04"); //47F00E
    Slide::startTime = *pattern.get_first<const uint32_t*>(8);
    pattern = hook::pattern("D1 F8 50 6A 10 56 6A 1A E8"); //4A0758
    Slide::leftSlideOperand = pattern.get_first<int8_t>(7);
    auto drawSprite = injector::GetBranchDestination(pattern.get_first(8), false);
    spriteSheetTest = (drawSprite + 8).get(); // test ax, ax
    injector::MakeJMP(drawSprite, InitSpriteLocals);
    // Run's pause check ends immediately before the call to MainLoop.
    auto pauseCheck = hook::pattern("66 39 ? ? ? ? ? 75 07"); //49DC6B
    // MainLoop loads DX and compares the demo mode in ESI with 2. The saved registers vary by release.
    auto mainLoop = hook::pattern("66 8B 15 ? ? ? ? ? ? ? ? ? ? ? ? 83 FE 02"); //49DFE0
    if (pauseCheck.size() == 1 && mainLoop.size() == 1) {
        auto call = pauseCheck.get_first<uint8_t>(9);
        Slide::mainLoopOffset = injector::GetRelativeOffset(mainLoop.get_first(), call + 5);
        Slide::mainLoopCall = call;
    }
    // EnterLevel starts with visibility already set. Re-arm at its loading screen's no-op call.
    pattern = hook::pattern("E8 ? ? ? ? E8 ? ? ? ? 3B F3 75 A9 8B 74 24 14 56 E8 ? ? ? ? A1 ? ? ? ? 8B 0D"); //4147D3
    Game::demoMode = *pattern.get_first<const int32_t*>(25);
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
    Game::buzz = *pattern.get_first<const uint8_t*>(2);
    Game::transition = *pattern.get_first<const int16_t*>(9);
    Game::transitionTimer = *pattern.get_first<const int16_t*>(16);
    BuzzActor::paused = *pattern.get_first<const int16_t*>(23);
    // Demo playback writes recorded input and skips the native input call.
    pattern = hook::pattern("75 09 66 89 15 ? ? ? ? EB 05 E8"); //49E0F8
    auto updateGameInputCall = pattern.get_first(11);
    Game::updateGameInput = injector::GetBranchDestination(updateGameInputCall, false).get();
    injector::MakeCALL(updateGameInputCall, BuzzActor::UpdateGameInput);
    pattern = hook::pattern("03 D0 52 E8 ? ? ? ? 83 C4 0C 5F 5E 5D 5B 81 C4 88 00 00 00 C3"); //441931
    auto setSkewPhaseCall = pattern.get_first(3);
    BuzzActor::setSkewPhase = injector::GetBranchDestination(setSkewPhaseCall, false).get();
    injector::MakeCALL(setSkewPhaseCall, BuzzActor::SetSkewPhase);

    /* Fix broken disk launcher at 60 FPS */
    if (iniReader.ReadBoolean(INI_KEY, "DiskFix", true)) {
        pattern = hook::pattern("89 44 24 18 C7 44 24 14 06 00 00 00"); //411068
        diskAngleSetup = pattern.get_first(12);
        injector::MakeJMP(pattern.get_first(0), StoreDiskYawDivisor);
    }

    /* Scale the close-range retreat of Zurg and other flying enemies by the elapsed ticks */
    if (iniReader.ReadBoolean(INI_KEY, "ZurgFix", true)) {
        auto retreatX = hook::pattern("C1 FB 04 2B CB 8B 5C 24 24 89 0E"); //407F8E
        auto retreatZ = hook::pattern("C1 FA 04 2B CA 89 4E 08 0F BF 46 0E"); //407FB0
        if (retreatX.size() == 1 && retreatZ.size() == 1) {
            // A two-tick update closes 1/16 of the gap to the retreat radius.
            static const auto step = [](uint32_t error) { return static_cast<int32_t>(error * *Game::speedMultiplier) >> 5; };
            struct RetreatX {
                void operator()(injector::reg_pack& regs) { regs.ecx -= step(regs.ebx); }
            };
            struct RetreatZ {
                void operator()(injector::reg_pack& regs) { regs.ecx -= step(regs.edx); }
            };
            injector::MakeInline<RetreatX>(retreatX.get_first());
            injector::MakeInline<RetreatZ>(retreatZ.get_first());
        }
    }

    /* Fix coins dropped by enemies bouncing low and disappearing early at 60 FPS */
    if (iniReader.ReadBoolean(INI_KEY, "EnemyCoinFix", true)) {
        pattern = hook::pattern("C1 E0 05 03 C2 3B C1 0F 8E A1 0C 00 00"); //4119EF
        coinFloorTest = pattern.get_first(5);
        injector::MakeJMP(pattern.get_first(0), CoinFloorTest); // replaces shl eax, 5; add eax, edx
        pattern = hook::pattern("3D 00 01 00 00 7D 06 66 C7 46 24 00 00"); //411A35
        injector::WriteMemory<uint8_t>(pattern.get_first(5), 0xEB, true); // jge -> jmp: a slow rebound does not end the coin (updates of changing length can cause one)
    }

    /* Let the coin counter reach 999 instead of 99 */
    if (iniReader.ReadBoolean(INI_KEY, "IncreaseCoinLimit", true)) {
        pattern = hook::pattern("66 3D 63 00"); //4101F3, 4A1639
        if (pattern.size() == 2) {
            for (size_t i = 0; i < 2; ++i)
                injector::WriteMemory<uint16_t>(pattern.get(i).get<void>(2), 999, true); // cmp ax, 99: the limit for an enemy's coin and for a level's coin
        }

        // HUD: the coin icon leaves no room before the tens digit, so the tens digit's call draws every digit, 12 units apart. The ones digit's call is removed.
        pattern = hook::pattern("52 6A 14 56 6A 33 E8 ? ? ? ? 66 8B 0D"); //4A079A
        static auto coins = *pattern.get_first<const int16_t*>(14);
        static void (__cdecl* drawDigit)(int, int, int, int, int, int, int, int, int, int);
        drawDigit = injector::MakeCALL(pattern.get_first(6), +[](int x, int y, int sheet, int frame, int red, int green, int blue, int flags, int scaleX, int scaleY) {
            for (int place = *coins < 100 ? 10 : 100; place; place /= 10, x += 12)
                drawDigit(x, y, sheet, 26 + *coins / place % 10, red, green, blue, flags, scaleX, scaleY); // frame 26 is the digit 0
        }).get();
        pattern = hook::pattern("51 6A 14 56 6A 3F E8"); //4A07E9
        injector::MakeNOP(pattern.get_first(6), 5); // the argument pushes stay for the caller's cleanup

        // Level results: the tens digit's call gets the count and draws the hundreds digit in the free place before the tens digit.
        pattern = hook::pattern("99 F7 F9 52 6A 4F 6A 7A 68 BE 00 00 00 E8"); //439D7E
        injector::WriteMemory<uint8_t>(pattern.get_first(3), 0x57, true); // push edx -> push edi: the count instead of its tens digit
        static void (__cdecl* drawTile)(int, int, int, int);
        drawTile = injector::MakeCALL(pattern.get_first(13), +[](int x, int y, int sheet, int count) {
            if (count >= 100)
                drawTile(x - 18, y, sheet, count / 100);
            drawTile(x, y, sheet, count / 10 % 10);
        }).get();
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
}

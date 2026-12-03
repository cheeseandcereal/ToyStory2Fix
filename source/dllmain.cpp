#include "stdafx.h"
#include "Display.h"
#include "Controller.h"
#include <mmsystem.h>
#include <shellapi.h>
#include <cfloat>
#include <cstdio>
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

namespace SteepFloor
{
    struct Contact { uint32_t face; const uint8_t* record; int16_t unused[11], push[3], unused2[2], platform; }; // push: for Buzz's next update; platform: the one under him, or -1
    const Contact* contact;
    const uint8_t* meshTypes;
    int passLength;

    // The normal of the static floor face that Buzz last touched, or null for a platform's face
    const int16_t* FloorNormal()
    {
        const int type = *reinterpret_cast<const int16_t*>(meshTypes + (contact->face & 0x7FF) * 0x34);
        if ((type != 6 && type != 7) || !contact->record) return nullptr;
        return reinterpret_cast<const int16_t*>(contact->record + ((contact->face & 0x4000) ? 0x26 : 0x20));
    }

    void __fastcall AdjustSweep(int32_t* velocity, int16_t* move)
    {
        if (*speedMultiplier != 1) return;
        const auto n = FloorNormal();
        if (!n || n[1] <= -12000 || n[1] >= -8192) return;

        // The game's signed steep push, before platform motion adds to the same velocity.
        const int divisor = n[1] * (3200 + passLength) / 32;
        const int pushX = -4096 * n[0] / divisor, pushZ = -4096 * n[2] / divisor;
        // One tick sweeps half the horizontal push of two ticks. Adjust Y to preserve separation along the floor normal.
        const int removedX = pushX - pushX / 2, removedZ = pushZ - pushZ / 2;
        const int sweepX = move[0] - removedX;
        const int sweepY = move[1] + (removedX * n[0] + removedZ * n[2]) / n[1];
        const int sweepZ = move[2] - removedZ;
        if (sweepX < INT16_MIN || sweepX > INT16_MAX || sweepY < INT16_MIN || sweepY > INT16_MAX ||
            sweepZ < INT16_MIN || sweepZ > INT16_MAX) return;

        // The game divides movement by elapsed ticks for velocity. At twice the update rate, a quarter push gives the same acceleration.
        velocity[0] += pushX / 4 - pushX;
        velocity[2] += pushZ / 4 - pushZ;
        move[0] = static_cast<int16_t>(sweepX);
        move[1] = static_cast<int16_t>(sweepY);
        move[2] = static_cast<int16_t>(sweepZ);
    }

    __declspec(naked) void BeginSweep()
    {
        __asm {
            cmp dword ptr [esp + 90h], 0       // unsplit pass
            mov [esp + 90h], edx               // replaced instruction: reuse the pass argument for the loop count
            jne done
            test edi, edi                      // Buzz's collision state
            jne done
            cmp byte ptr [ebp + 1], 1          // previous floor contact
            jne done
            mov ecx, ebx                       // full velocity
            lea edx, [esp + 5Ch]               // local sweep
            jmp AdjustSweep
        done:
            ret
        }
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

namespace TwoTickStep
{
    // At 30 FPS the game moves Buzz two ticks per update, and the slope code's fixed-size terms (footing probe and offset, steep push) fit that length.
    // In a chain frames pair up: the first runs the game's update with two ticks and shows Buzz halfway, the second runs none and shows him at its end.
    struct Platform { int32_t origin[3]; int16_t angle[3], unused, velocity[3], stepVelocity[3], turn[3], stepTurn[3]; void* face; int16_t mesh; uint16_t flags; };
    uint16_t *input, *previousInput; // the game's input words: this frame's after its masking, and the last frame's
    const uint32_t* actionState; // Buzz's state as his last update found it: bit 0 support, bit 5 a long fall or its landing, bit 16 a slide surface
    int32_t* stepEffects; // the frame's footstep and landing effects: Buzz's update clears them, then sets bit 2 on a slide
    uint8_t* twoTickPulse; // how often the game's two-tick period ended in the last frame, which Buzz's update reads
    Platform* platforms; // 32
    const int16_t* reach; // the platforms that Buzz's last collision pass found within his reach
    const int32_t* reachCount;
    int16_t* shadowCount; // of the frame's shadow records
    void (__cdecl* handleGameplay)(uint8_t* buzz);
    void (__cdecl* queueShadow)(int x, int floorY, int z, int size);
    void* afterGameplay; // the game's instruction after its call of handleGameplay
    bool chain; // pairs go on in the air and on any static floor that slides Buzz
    bool launch; // this frame's update is to launch a Jump, which starts a chain
    bool pair; // a pair is under way: the next frame without an update completes it
    bool skipped; // the last frame ran no update
    bool restored; // this frame began from a restored state: nothing kept from the last frame holds for it
    uint32_t tilting; // bit n: TiltingPlatformFix ran for platform n in the last frame and, if that frame was the first of a pair, showed it halfway
    const uint8_t periods[] = { 2, 3, 4, 5, 6, 7, 8, 16, 32, 64 }; // of the game's tick counts, of which tickParity is the first
    uint8_t clock[sizeof(periods)]; // those counts after this frame
    uint16_t updateInput, frameInput; // the input of the last update, and the game's previous input while an update runs
    uint16_t jumpTap; // Jump went down on the frame without an update, after an update that had it up
    uint32_t frameTicks;
    uint8_t framePulse; // the frame's delta and two-tick pulse while an update runs
    int32_t last[3], end[3]; // Buzz's position as the last frame left it, and where the pair's update put him
    int32_t floorY; // his floor height before the update
    int16_t queued; // the shadow count before the update

    // The game reads stack words that it has not written. The hook is entered by a jump and its C++ runs on this stack, so the game's stays as it is.
    uint32_t stack[4096];
    void* stackTop = stack + 4096;
    void* gameStack;

    // A platform whose bit in tilting is set and that does not travel, on a frame whose pair begins on the tick between two steps of TiltingPlatformFix.
    // Such a pair turns the platform by its queued step with its update, as at 30 FPS, and its frame without an update turns it no further than that.
    bool CanPairWith(int platform)
    {
        return (tilting >> platform & 1) && !(platforms[platform].flags & 0x80) && clock[0] == static_cast<uint8_t>(pair); // such a pair leaves the tick count even, then odd
    }

    // A frame without an update moves the platforms without Buzz's sweep, which pushes and carries him.
    // It must not follow an update that found a platform under him, nor move one within his reach, unless frames can pair with that platform.
    bool PlatformNear()
    {
        const int under = SteepFloor::contact->platform;
        if (under != -1 && !CanPairWith(under)) return true;
        for (int i = 0; i < *reachCount; ++i) {
            const auto& platform = platforms[reach[i]];
            if ((platform.flags & 0x80) || ((platform.flags & 8) && !CanPairWith(reach[i]) && (platform.turn[0] || platform.turn[1] || platform.turn[2]))) return true;
        }
        return false;
    }

    // Starts, keeps or ends the chain. Returns whether this frame's update can be the first of a pair.
    bool UpdateChain(const uint8_t* buzz)
    {
        // A chain ends with any button but Jump and the menu and camera buttons 0x309. Buzz's update does not read those four, which MainLoop leaves in a locked Buzz's input.
        // The first-person view, ledges, ziplines, poles, swings and gadgets keep the game's own updates. So do a conveyor or fan push, sized for the frame's ticks, and a platform that frames cannot pair with.
        const auto push = SteepFloor::contact->push;
        if ((*input & ~(Controller::Jump | 0x309)) || (*actionState & ~0x10021) || push[0] || push[1] || push[2] || PlatformNear())
            return chain = false;
        const int jump = *reinterpret_cast<const int16_t*>(buzz + 0x8C), grace = *reinterpret_cast<const int16_t*>(buzz + 0x9C);
        if (*reinterpret_cast<const uint16_t*>(buzz + 0x8E) || grace > 0) { // floor contact or support grace
            // The mesh of the face that he last touched: its type and, 0x20 bytes below, the platform of a platform's mesh
            const auto mesh = SteepFloor::meshTypes + (SteepFloor::contact->face & 0x7FF) * 0x34;
            if (*reinterpret_cast<const int16_t*>(mesh) == 8 && CanPairWith(*reinterpret_cast<const int32_t*>(mesh - 0x20)))
                return chain = true;
            const auto normal = SteepFloor::FloorNormal();
            if (!normal || !((normal[0] >> 9) || (normal[2] >> 9))) // a footing hit moves Buzz by these
                return chain = false;
            // Below the game's steep limit one tick per update stands and slides as two ticks do, but lands a Jump elsewhere.
            // A chain starts there with the update that launches one: the game does in these jump states with support grace.
            if (!chain && normal[1] <= -12000)
                return launch = (*input & Controller::Jump) && grace > 0 && (jump == 0 || jump == 2 || jump == 3);
            chain = true;
        }
        return chain;
    }

    // What the rest of a frame needs from Buzz's update
    void SkipUpdate(const int32_t* position)
    {
        *stepEffects &= 4;
        queueShadow(position[0], position[0x84 / 4], position[2], 100);
        // Buzz's collision step moves the platforms. Move each by its velocity and turn, as that step moves a platform out of his reach.
        const auto meshes = const_cast<uint8_t*>(SteepFloor::meshTypes) - 0x2C; // 0x34 bytes each: the origin, and the bounds' minimum at 0x14
        for (auto platform = platforms; platform != platforms + 32; ++platform) {
            if (platform->mesh <= 0) continue; // a descriptor without a mesh has -1
            const auto origin = reinterpret_cast<int32_t*>(meshes + platform->mesh * 0x34);
            for (int axis = 0; axis < 3; ++axis) {
                if (platform->flags & 0x80) { // moving
                    origin[axis] += platform->velocity[axis];
                    if (axis != 1) origin[5 + axis] += platform->velocity[axis];
                }
                if (platform->flags & 8) // turning
                    platform->angle[axis] += platform->turn[axis];
            }
        }
    }

    // Before the game's call of Buzz's update. Returns whether the update runs on this frame.
    bool Begin()
    {
        const auto buzz = const_cast<uint8_t*>(BuzzActor::actor);
        const auto position = reinterpret_cast<int32_t*>(buzz);
        // A restored state: the game's tick counts are not the ones that the last frame left. What follows then depends on the game's state alone.
        restored = std::memcmp(tickParity, clock, sizeof(clock)) != 0;
        // A teleport or a respawn: Buzz is not where the last frame left him. That frame starts no pair.
        const bool moved = !restored && std::memcmp(position, last, sizeof(last)) != 0;
        if (restored) tilting = 0;
        if (restored || moved)
            pair = chain = skipped = false;
        uint32_t ticks = frameTicks = *speedMultiplier;
        for (size_t i = 0; i < sizeof(clock); ++i)
            clock[i] = (tickParity[i] + ticks) % periods[i];
        if (pair) {
            std::memcpy(position, end, sizeof(end));
            if (!PlatformNear()) --ticks; // a platform that started to move after the update: this frame runs one too
            if (ticks) // the first frame showed these platforms halfway
                for (int i = 0; i < 32; ++i)
                    if (tilting >> i & 1) { // this frame's update finds it at its full turn, where the pair's update swept Buzz against it
                        platforms[i].angle[2] += platforms[i].turn[2];
                        platforms[i].turn[2] = 0;
                    }
        }
        std::memcpy(last, position, sizeof(last));
        pair = ticks && !moved && UpdateChain(buzz) && ticks == 1; // a pair starts only in a frame with one tick remaining; a frame with two or three remaining starts none, but it can start a chain
        tilting = 0; // until the level code of this frame steps a platform
        if (!ticks) {
            SkipUpdate(position);
            skipped = true;
            jumpTap = *input & ~updateInput & Controller::Jump;
            return false;
        }
        *speedMultiplier = pair ? 2 : ticks; // a dropped frame runs its remaining ticks
        framePulse = *twoTickPulse;
        if (pair) *twoTickPulse = 1; // as after a frame of two ticks
        frameInput = *previousInput;
        if (skipped) {
            *previousInput = updateInput; // the game reads input once per update: a press on the frame without one stays a press
            if (buzz[0x40] & 4) jumpTap = 0; // Buzz was locked since that frame: MainLoop has masked this frame's input
            jumpTap &= ~*input;
            *input |= jumpTap; // the game reads Jump as a level: a tap within that frame is down for this update
        }
        floorY = position[0x84 / 4];
        queued = *shadowCount;
        return true;
    }

    // After the update
    void End()
    {
        const auto position = reinterpret_cast<int32_t*>(const_cast<uint8_t*>(BuzzActor::actor));
        *speedMultiplier = frameTicks;
        *twoTickPulse = framePulse;
        if (skipped) {
            *previousInput = frameInput | (*previousInput & ~updateInput); // with what the update marked in it as handled
            *input &= ~jumpTap;
        }
        skipped = false;
        updateInput = *input;
        chain = chain || (launch && reinterpret_cast<const int16_t*>(position)[0x8C / 2] == 1); // the jump state of a launch
        launch = false;
        if (pair) {
            std::memcpy(end, position, sizeof(end));
            // An update that put Buzz on a ledge, a zipline, a pole or a swing moved him before its sweep: he shows at its end at once.
            if (!std::memcmp(position + 0x5C / 4, last, sizeof(last))) { // where the sweep began
                for (int axis = 0; axis < 3; ++axis)
                    position[axis] = last[axis] + (end[axis] - last[axis]) / 2;
                if (*shadowCount > queued) { // his shadow, which the update queued at its end: queue it where he shows, on a floor halfway
                    *shadowCount = queued;
                    queueShadow(position[0], position[0x84 / 4] - (position[0x84 / 4] - floorY) / 2, position[2], 100);
                }
            }
        }
        std::memcpy(last, position, sizeof(last));
    }

    __declspec(naked) void Hook()
    {
        __asm {
            mov gameStack, esp
            mov esp, stackTop
            call Begin
            mov esp, gameStack
            test al, al
            jz done
            call dword ptr [handleGameplay] // at the stack pointer of the game's call, with its argument
            mov gameStack, esp
            mov esp, stackTop
            call End
            mov esp, gameStack
        done:
            jmp dword ptr [afterGameplay]
        }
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

    // The startup CPU benchmark divides can divide by zero on modern fast CPUs, so we patch it to avoid that.
    pattern = hook::pattern("B9 0A 00 00 00 F7 F9 A3 ? ? ? ? B8 C0 DA 00 00 99 F7 3D"); //47F053
    if (pattern.size() == 1) {
        static auto averageTime = *pattern.get_first<uint32_t*>(8);
        struct StoreBenchmarkAverage {
            void operator()(injector::reg_pack& regs) { *averageTime = regs.eax ? regs.eax : 1; }
        };
        injector::MakeInline<StoreBenchmarkAverage>(pattern.get_first(7));
    }

    CIniReader iniReader("ToyStory2Fix.ini");
    constexpr char* INI_KEY = "ToyStory2Fix";

    pattern = hook::pattern("8B 0D ? ? ? ? 2B F1 3B"); //4011DF
    speedMultiplier = *pattern.get_first<uint32_t*>(2);
    pattern = hook::pattern("8A 0D ? ? ? ? 53 02 C8 33 DB 32 D2 80 F9 02"); //4A2965
    tickParity = *pattern.get_first<const uint8_t*>(2);
    TwoTickStep::twoTickPulse = *pattern.get_first<uint8_t*>(0x17); // mov [pulse],dl

    pattern = hook::pattern("FF 15 ? ? ? ? 2B 05 ? ? ? ? 50 E8 ? ? ? ? 83 C4 04"); //47F00E
    Slide::startTime = *pattern.get_first<const uint32_t*>(8);
    pattern = hook::pattern("D1 F8 50 6A 10 56 6A 1A E8"); //4A0758
    Slide::leftSlideOperand = pattern.get_first<int8_t>(7);
    auto drawSprite = injector::GetBranchDestination(pattern.get_first(8), false);
    spriteSheetTest = (drawSprite + 8).get(); // test ax, ax
    injector::MakeJMP(drawSprite, InitSpriteLocals);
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
    Display::uncapTextureSize = iniReader.ReadBoolean(INI_KEY, "UncapTextureSize", false);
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
    // The native fatal handler writes toy2.err, shows a dialog unless suppressed, and exits.
    pattern = hook::pattern("68 ? ? ? ? 6A 67 68 ? ? ? ? E8 ? ? ? ? 83 C4 08 FF D0 83 C4 04"); //412B82
    if (pattern.size() == 1)
        Display::getErrorHandler = injector::GetBranchDestination(pattern.get_first(12), false).get();
    pattern = hook::pattern("85 C0 75 0A C7 05 ? ? ? ? 01 00 00 00 8B 81 38 01 00 00"); //412BFF
    if (pattern.size() == 1)
        Display::suppressErrorDialog = *pattern.get_first<DWORD*>(6);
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
            static const auto step = [](uint32_t error) { return static_cast<int32_t>(error * *speedMultiplier) >> 5; };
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

    /* Start the game with the chosen music and sfx volume */
    int startupVolume = iniReader.ReadInteger(INI_KEY, "StartupVolume", -1);
    if (startupVolume >= 0 && startupVolume <= 10) { // the range of the game's volume sliders
        pattern = hook::pattern("6A 08 6A 08 66 89 ? ? ? ? ? 89 ? ? ? ? ? 66 89 ? ? ? ? ? 66 89 ? ? ? ? ? 66 C7 05 ? ? ? ? 17 00 C6 05 ? ? ? ? C0 C6 05 ? ? ? ? 08 C6 05 ? ? ? ? 08 E8"); //49D94B
        for (int immediate : {1, 3, 0x35, 0x3C}) // push 8; push 8 (the sfx and music volume to apply); mov [music slider], 8; mov [sfx slider], 8
            injector::WriteMemory(pattern.get_first(immediate), uint8_t(startupVolume), true);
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

    /* Fix fast tilting platforms at 60 FPS */
    if (iniReader.ReadBoolean(INI_KEY, "TiltingPlatformFix", true)) {
        // The game steps a tilting platform once per update: torques for the update's ticks, then an angle step sized for two ticks.
        // At one tick per update, step it with two ticks on every second update and, outside a pair of SlopeFix, queue the angle step in two halves, one per update.
        pattern = hook::pattern("66 83 3D ? ? ? ? 00 55 8B 6C 24 20 56 57 0F 84"); //49EC18
        static auto riderFall = *pattern.get_first<int32_t*>(0xD1); // Buzz's downward speed before his collision step, which only his torque reads
        static int32_t stepTicks, fallBefore; // the ticks that this update steps, that speed in the first update of the two
        static bool rode[32]; // per platform: the first update of the two found Buzz standing on it
        static int (__cdecl* getFlags)(int);
        getFlags = injector::MakeCALL(pattern.get_first(0x16), +[](int platform) {
            const auto buzz = const_cast<uint8_t*>(BuzzActor::actor);
            const auto fall = reinterpret_cast<int32_t*>(buzz + 0x6C);
            const bool jumping = *reinterpret_cast<const int16_t*>(buzz + 0x8C); // his jump state stays set until he stands with Jump up
            int flags = *reinterpret_cast<const uint16_t*>(buzz + 0x8E) ? getFlags(platform) : 0; // 2: Buzz stands on it, 0x10: it holds him
            const bool rides = (flags & 3) == 2;
            const bool lifeStart = *BuzzActor::transition == 0 && *BuzzActor::transitionTimer == 90; // the first update of a level or a life has one tick at every frame rate
            stepTicks = *speedMultiplier;
            if (stepTicks == 1 && !lifeStart) {
                // Step on the updates that end where the updates of a 30 FPS game end after a level entry. The game counts an update's ticks after the level code.
                stepTicks = *tickParity ? 0 : 2;
                // On a platform that holds him, Buzz's update adds 32 to his downward movement: 8 per tick of speed in an update of two ticks, 32 in an update of one.
                if ((flags & 0x10) && !jumping && *fall && !TwoTickStep::pair && !TwoTickStep::skipped) { // a landing clears his speed; a pair of SlopeFix has one update, of two ticks
                    *fall -= 24;
                    // With 144 to 179 units of movement his next update can miss the floor without landing him anew, and he sinks into the platform. The 30 FPS cycle lands him with 180: two ticks at a speed of 90.
                    if (*fall >= 144 && *fall < 180)
                        *fall = 180;
                }
                if (!stepTicks)
                    fallBefore = *riderFall;
                else if (rode[platform] && !TwoTickStep::restored) {
                    if (rides)
                        *riderFall = fallBefore; // both updates found Buzz standing on it: his torque takes his speed in the first
                    else if (!jumping)
                        flags = 2; // only the first did: his torque still counts in this step, unless his jump state is set
                }
            }
            rode[platform] = rides && !stepTicks;
            return flags;
        }).get();
        injector::MakeNOP(pattern.get_first(0xF), 6); // je past the call above when Buzz has no floor contact
        for (int read : {0xE6, 0x107, 0x128, 0x15C, 0x187}) // the frame delta of Buzz's torque, the platform's own torque and the friction
            injector::WriteMemory(pattern.get_first(read), &stepTicks, true);
        struct TiltStep
        {
            void operator()(injector::reg_pack& regs)
            {
                const int whole = (int)regs.eax / *reinterpret_cast<int*>(regs.esp + 0x44); // the angle moves by angular velocity / divisor per two ticks
                if (stepTicks) { // the game's step, also on a frame without an update of SlopeFix, or in an update of one tick its larger half
                    regs.eax = stepTicks == *speedMultiplier || TwoTickStep::skipped ? whole : whole - whole / 2;
                    if (TwoTickStep::pair) return; // no mark in the first frame of a pair: near Buzz, the next frame has to turn the platform by this step with an update
                } else if (TwoTickStep::pair) {
                    // The first frame of a pair, whose update of two ticks turned the platform. Half of the queued step is taken back, so that the platform shows halfway, as Buzz does:
                    // that half is the step that the frame without an update applies. ecx: the angle that the game adds the step to.
                    auto& platform = TwoTickStep::platforms[regs.ebx];
                    regs.eax = platform.turn[2] - platform.turn[2] / 2;
                    platform.angle[2] -= regs.eax;
                    regs.ecx -= regs.eax;
                } else {
                    // On the stop that its angular velocity points away from, the step before took the platform there and the game reversed the velocity: no second half follows.
                    const bool stopped = (int)regs.ecx == 4 * *reinterpret_cast<int*>(regs.esp + (whole < 0 ? 0x40 : 0x3C)); // ecx: the angle
                    regs.eax = stopped ? 0 : whole / 2;
                }
                TwoTickStep::tilting |= 1u << regs.ebx; // ebx: the platform
            }
        };
        injector::MakeInline<TiltStep>(pattern.get_first(0x1B6));
    }

    /* Fix coins dropped by enemies bouncing low and disappearing early at 60 FPS */
    const bool enemyCoinFix = iniReader.ReadBoolean(INI_KEY, "EnemyCoinFix", true);
    if (enemyCoinFix) {
        pattern = hook::pattern("C1 E0 05 03 C2 3B C1 0F 8E A1 0C 00 00"); //4119EF
        coinFloorTest = pattern.get_first(5);
        injector::MakeJMP(pattern.get_first(0), CoinFloorTest); // replaces shl eax, 5; add eax, edx
        pattern = hook::pattern("3D 00 01 00 00 7D 06 66 C7 46 24 00 00"); //411A35
        injector::WriteMemory<uint8_t>(pattern.get_first(5), 0xEB, true); // jge -> jmp: a slow rebound does not end the coin (updates of changing length can cause one)
    }

    /* Fix Buzz sliding fast on slopes at 60 FPS */
    if (iniReader.ReadBoolean(INI_KEY, "SlopeFix", true)) {
        struct FootingOffset
        {
            void operator()(injector::reg_pack& regs)
            {
                // Each footing hit adds the floor normal's X and Z, shifted right by 9, to Buzz's movement: a step sized for two ticks.
                // An update gets half of it per tick, rounded down, or up when the game's tick count is odd: every two ticks add the whole step.
                const int ticks = *speedMultiplier, odd = *tickParity;
                auto scale = [=](int16_t normal) { return std::min<int>((((normal >> 9) * ticks + odd) >> 1) * 512, INT16_MAX); };
                auto secondZ = reinterpret_cast<int16_t*>(regs.esp + 0x2A);
                regs.eax = scale(regs.eax); // X
                regs.ebp = scale(regs.ebp); // Z of the floor's first triangle
                *secondZ = scale(*secondZ); // Z of its second triangle
                regs.ecx = *reinterpret_cast<uint32_t*>(regs.esp + 0x94); // replaced instruction
            }
        };
        pattern = hook::pattern("66 8B 44 24 20 8B 8C 24 94 00 00 00"); //48423D
        injector::MakeInline<FootingOffset>(pattern.get_first(5), pattern.get_first(12));
        pattern = hook::pattern("66 8B 44 24 26 8B 8C 24 94 00 00 00"); //48429B
        injector::MakeInline<FootingOffset>(pattern.get_first(5), pattern.get_first(12));

        pattern = hook::pattern("8B 8F ? ? ? ? 8B C1 25 FF 07 00 00 8D 14 40 8D 04 90 C1 E0 02 66 83 B8 ? ? ? ? 08"); //4844B6
        SteepFloor::contact = *pattern.get_first<const SteepFloor::Contact*>(2);
        SteepFloor::meshTypes = *pattern.get_first<const uint8_t*>(25);
        pattern = hook::pattern("8D 04 80 8D 04 80 8D 04 80 C1 E0 06 99 81 E2 FF 0F 00 00"); //4848C6
        // The three LEAs multiply EAX by 125. Save the original length of every pass before the platform update.
        uint8_t saveLength[] = {0x89, 0x35, 0, 0, 0, 0, 0x6B, 0xC0, 125}; // mov [passLength], esi; imul eax, eax, 125
        const auto length = &SteepFloor::passLength;
        std::memcpy(saveLength + 2, &length, sizeof(length));
        injector::WriteMemoryRaw(pattern.get_first(), saveLength, sizeof(saveLength), true);
        pattern = hook::pattern("83 C2 03 89 94 24 8C 00 00 00 66 83 BC 24 8C 00 00 00 00"); //485431
        injector::MakeNOP(pattern.get_first(8), 2);
        injector::MakeCALL(pattern.get_first(3), SteepFloor::BeginSweep);

        // MainLoop masks the input of a locked Buzz, clears the shadow count, then updates the cutscene and Buzz.
        pattern = hook::pattern("66 81 25 ? ? ? ? 09 03 E8 ? ? ? ? E8 ? ? ? ? 68 ? ? ? ? E8"); //49E124
        TwoTickStep::input = *pattern.get_first<uint16_t*>(3);
        auto gameplayCall = pattern.get_first(24);
        auto handleGameplay = injector::GetBranchDestination(gameplayCall, false); //436220
        TwoTickStep::handleGameplay = handleGameplay.get();
        TwoTickStep::stepEffects = injector::ReadMemory<int32_t*>(handleGameplay + 11); // mov [effects],ebx
        TwoTickStep::afterGameplay = pattern.get_first(29);
        pattern = hook::pattern("66 8B 15 ? ? ? ? 81 E2 00 04 00 00 66 85 D2 75 ? A1 ? ? ? ? 25 7F FF 0F 00"); //436860
        TwoTickStep::previousInput = *pattern.get_first<uint16_t*>(3);
        TwoTickStep::actionState = *pattern.get_first<const uint32_t*>(19);
        pattern = hook::pattern("8B 46 08 8B 8E 84 00 00 00 8B 16 6A 64 50 51 52 E8"); //436AE6
        auto queueShadow = injector::GetBranchDestination(pattern.get_first(16), false); //4857E0
        TwoTickStep::queueShadow = queueShadow.get();
        TwoTickStep::shadowCount = injector::ReadMemory<int16_t*>(queueShadow + 0x3D); // mov cx,[count]
        pattern = hook::pattern("8D 14 40 8D 14 90 F6 04 95 ? ? ? ? 08 0F 84"); //4844E0
        TwoTickStep::platforms = reinterpret_cast<TwoTickStep::Platform*>(*pattern.get_first<uint8_t*>(9) - offsetof(TwoTickStep::Platform, flags));
        pattern = hook::pattern("8B 15 ? ? ? ? 66 8B 7E 0C 66 89 3C 55"); //484E08
        TwoTickStep::reachCount = *pattern.get_first<const int32_t*>(2);
        TwoTickStep::reach = *pattern.get_first<const int16_t*>(14);
        injector::MakeJMP(gameplayCall, TwoTickStep::Hook);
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
    Controller::enhanced = iniReader.ReadBoolean(INI_KEY, "EnhancedControllerSupport", true);
    Controller::rightStickCamera = iniReader.ReadBoolean(INI_KEY, "BindRightAnalogStickToCamera", true);
    if (Controller::enhanced || Controller::rightStickCamera) {
        pattern = hook::pattern("66 8B 3D ? ? ? ? BB C0 2B 00 00"); //414C6E
        Controller::actions = *pattern.get_first<uint16_t*>(3);
        pattern = hook::pattern("68 ? ? ? ? 6A 50 50 8B 08 FF 51 24"); //414C47
        injector::MakeCALL(pattern.get_first(8), Controller::ReadJoystick); // replaces mov ecx,[eax]; call [ecx+24h] (GetDeviceState)
    }
    if (Controller::enhanced) {
        pattern = hook::pattern("B9 ? ? ? ? 8B 31 81 FE 00 04 00 00 7C 15"); //414C91
        Controller::bindings = *pattern.get_first<Controller::Binding*>(1);
        pattern = hook::pattern("A3 ? ? ? ? 89 0D ? ? ? ? 66 89 3D ? ? ? ? 5F 5E 5D 5B C3"); //414DF4
        Controller::movement = *pattern.get_first<int32_t*>(1);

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
    if (enemyCoinFix || specialPauseMenu) {
        // RenderGame passes nine unwritten words to this setter. The portal flood reads only the matrix set from the camera.
        pattern = hook::pattern("8D 94 24 8C 00 00 00 52 E8 ? ? ? ? 57 56 E8"); //44126C
        injector::MakeNOP(pattern.get_first(8), 5); // keep the argument push for the caller's shared cleanup
    }
    if (specialPauseMenu) {
        pattern = hook::pattern("83 C4 08 E8 ? ? ? ? 5F 5E 5D 5B 83 C4 20 C3"); //49E5FC
        auto menu = injector::MakeCALL(pattern.get_first(3), Controller::SpecialPauseMenu); //49F4B0
        Controller::pauseMenu = menu.get();
        Controller::pauseActions = injector::ReadMemory<uint16_t*>(menu + 3); // mov ax,[current]
        Controller::previousPauseActions = injector::ReadMemory<uint16_t*>(menu + 28); // test [previous],bl
        Controller::pausePage = injector::ReadMemory<uint16_t*>(menu + 0x39); // mov word ptr [page],4
    } else if (Controller::enhanced) {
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

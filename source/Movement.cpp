#include "stdafx.h"
#include "Features.h"
#include "Game.h"
#include <algorithm>
#include <cstring>

namespace
{
    const uint8_t* tickParity;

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
            if (*Game::speedMultiplier != 1) return;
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
        const int periods = (*tickParity + *Game::speedMultiplier) / 2; // two-tick periods that this update completes
        pushStrengthStep = std::min<int>(256 * periods, 4096 - *pushStrength); // 256 per period, up to full strength
        pushBuzz(index, x, y, z);
        pushStrengthStep = 256;
        for (int axis = 0; axis < 3; ++axis)
            pushed[axis] += pendingPush[axis];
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
            if ((*input & ~(Game::Jump | 0x309)) || (*actionState & ~0x10021) || push[0] || push[1] || push[2] || PlatformNear())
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
                    return launch = (*input & Game::Jump) && grace > 0 && (jump == 0 || jump == 2 || jump == 3);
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
            const auto buzz = const_cast<uint8_t*>(Game::buzz);
            const auto position = reinterpret_cast<int32_t*>(buzz);
            // A restored state: the game's tick counts are not the ones that the last frame left. What follows then depends on the game's state alone.
            restored = std::memcmp(tickParity, clock, sizeof(clock)) != 0;
            // A teleport or a respawn: Buzz is not where the last frame left him. That frame starts no pair.
            const bool moved = !restored && std::memcmp(position, last, sizeof(last)) != 0;
            if (restored) tilting = 0;
            if (restored || moved)
                pair = chain = skipped = false;
            uint32_t ticks = frameTicks = *Game::speedMultiplier;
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
                jumpTap = *input & ~updateInput & Game::Jump;
                return false;
            }
            *Game::speedMultiplier = pair ? 2 : ticks; // a dropped frame runs its remaining ticks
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
            const auto position = reinterpret_cast<int32_t*>(const_cast<uint8_t*>(Game::buzz));
            *Game::speedMultiplier = frameTicks;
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
}

void Movement::Install(CIniReader& iniReader)
{
    auto pattern = hook::pattern("8A 0D ? ? ? ? 53 02 C8 33 DB 32 D2 80 F9 02"); //4A2965
    tickParity = *pattern.get_first<const uint8_t*>(2);
    TwoTickStep::twoTickPulse = *pattern.get_first<uint8_t*>(0x17); // mov [pulse],dl

    /* Fix fast conveyor belts at 60 FPS */
    if (iniReader.ReadBoolean(INI_KEY, "ConveyorFix", false)) {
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
                const int ticks = *Game::speedMultiplier;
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
    if (iniReader.ReadBoolean(INI_KEY, "TiltingPlatformFix", false)) {
        // The game steps a tilting platform once per update: torques for the update's ticks, then an angle step sized for two ticks.
        // At one tick per update, step it with two ticks on every second update and, outside a pair of SlopeFix, queue the angle step in two halves, one per update.
        pattern = hook::pattern("66 83 3D ? ? ? ? 00 55 8B 6C 24 20 56 57 0F 84"); //49EC18
        static auto riderFall = *pattern.get_first<int32_t*>(0xD1); // Buzz's downward speed before his collision step, which only his torque reads
        static int32_t stepTicks, fallBefore; // the ticks that this update steps, that speed in the first update of the two
        static bool rode[32]; // per platform: the first update of the two found Buzz standing on it
        static int (__cdecl* getFlags)(int);
        getFlags = injector::MakeCALL(pattern.get_first(0x16), +[](int platform) {
            const auto buzz = const_cast<uint8_t*>(Game::buzz);
            const auto fall = reinterpret_cast<int32_t*>(buzz + 0x6C);
            const bool jumping = *reinterpret_cast<const int16_t*>(buzz + 0x8C); // his jump state stays set until he stands with Jump up
            int flags = *reinterpret_cast<const uint16_t*>(buzz + 0x8E) ? getFlags(platform) : 0; // 2: Buzz stands on it, 0x10: it holds him
            const bool rides = (flags & 3) == 2;
            const bool lifeStart = *Game::transition == 0 && *Game::transitionTimer == 90; // the first update of a level or a life has one tick at every frame rate
            stepTicks = *Game::speedMultiplier;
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
                    regs.eax = stepTicks == *Game::speedMultiplier || TwoTickStep::skipped ? whole : whole - whole / 2;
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

    /* Fix Buzz sliding fast on slopes at 60 FPS */
    if (iniReader.ReadBoolean(INI_KEY, "SlopeFix", true)) {
        struct FootingOffset
        {
            void operator()(injector::reg_pack& regs)
            {
                // Each footing hit adds the floor normal's X and Z, shifted right by 9, to Buzz's movement: a step sized for two ticks.
                // An update gets half of it per tick, rounded down, or up when the game's tick count is odd: every two ticks add the whole step.
                const int ticks = *Game::speedMultiplier, odd = *tickParity;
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
}

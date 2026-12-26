#include "Features.h"
#include <algorithm>
#include <tuple>

void Sound::Install(CIniReader& iniReader)
{
    hook::pattern pattern;
    /* Start the game with the chosen music and sfx volume */
    int startupVolume = ReadInteger(iniReader, "StartupVolume", -1);
    if (startupVolume >= 0 && startupVolume <= 10) { // the range of the game's volume sliders
        pattern = hook::pattern("6A 08 6A 08 66 89 ? ? ? ? ? 89 ? ? ? ? ? 66 89 ? ? ? ? ? 66 89 ? ? ? ? ? 66 C7 05 ? ? ? ? 17 00 C6 05 ? ? ? ? C0 C6 05 ? ? ? ? 08 C6 05 ? ? ? ? 08 E8"); //49D94B
        for (int immediate : {1, 3, 0x35, 0x3C}) // push 8; push 8 (the sfx and music volume to apply); mov [music slider], 8; mov [sfx slider], 8
            injector::WriteMemory(pattern.get_first(immediate), uint8_t(startupVolume), true);
    }

    /* Play sound effects and music at the levels of the PlayStation version */
    if (iniReader.ReadBoolean(INI_KEY, "AudioMixFix", true)) {
        pattern = hook::pattern("8B 44 24 10 8B 15 ? ? ? ? 53 55 8B 48 08 56 8B 35 ? ? ? ? 57 8B 38 2B CE 8B 70 04 A1 ? ? ? ? 2B F2 2B F8 0F BF 05"); //4A3810
        static auto camera = *pattern.get_first<const int32_t*>(0x1F); // position
        static auto view = *pattern.get_first<const int16_t*>(0x2A); // matrix: rows right, down and forward, 4096 is 1.0

        // The PlayStation's level of a sound in the left and right speaker: its volume, lowered by its distance from the camera and panned by its angle to the view axis.
        static auto speakerLevels = [](const int32_t* position, int volume) -> std::pair<int, int> {
            if (!view[6] && !view[7] && !view[8]) return {}; // no camera yet: a scene load clears it, and the level select requests its sound before setting one
            double offset[3] = {}; // of the sound from the camera: right, down and forward, in units of 128
            for (int row = 0; row < 3; ++row)
                for (int axis = 0; axis < 3; ++axis)
                    offset[row] += (double(position[axis]) - camera[axis]) * view[3 * row + axis] / (128 * 4096);
            offset[0] *= 2.56; // the PlayStation counts the offset to the side 2.56 times
            const double level = std::max<double>(0, 2400 - sqrt(offset[0] * offset[0] + offset[1] * offset[1] + offset[2] * offset[2])) / 18 * volume / 128;
            const double angle = atan2(offset[0], fabs(offset[2])); // to the view axis, ahead or behind; positive to the right
            if (fabs(angle) > M_PI / 4) return angle > 0 ? std::pair(0, int(level)) : std::pair(int(level), 0); // to the side: one speaker
            return {int(level * cos(angle + 3 * M_PI / 16)), int(level * cos(angle - 3 * M_PI / 16))};
        };

        // One-shot with a position: replace the game's own levels (4A3827 to 4A392B).
        struct OneShotLevels {
            void operator()(injector::reg_pack& regs) {
                std::tie(regs.edi, regs.esi) = speakerLevels(*reinterpret_cast<const int32_t**>(regs.esp + 0x20), *reinterpret_cast<int*>(regs.esp + 0x1C));
            }
        };
        injector::MakeInline<OneShotLevels>(pattern.get_first(0x17), pattern.get_first(0x11B));

        // A character's one-shot (4A3C90 to 4A3D95): the game's levels leave out the volume.
        struct ActorLevels {
            void operator()(injector::reg_pack& regs) {
                const int volume = *reinterpret_cast<int*>(regs.esp + 0x20);
                auto [left, right] = speakerLevels(*reinterpret_cast<const int32_t**>(regs.esp + 0x24), volume);
                const int louder = std::max<int>(left, right);
                if (*reinterpret_cast<int*>(regs.esp + 0x28) && louder > 0) { // a spoken line keeps its volume at any distance in range
                    left = left * volume / louder;
                    right = right * volume / louder;
                }
                regs.edi = left;
                regs.esi = right;
            }
        };
        pattern = hook::pattern("8B 44 24 14 53 55 56 85 C0 57 0F 84 07 01 00 00 8B 48 08 8B 15 ? ? ? ? 8B 70 04 8B 38 A1"); //4A3C80
        injector::MakeInline<ActorLevels>(pattern.get_first(0x10), pattern.get_first(0x115));

        // Looping sound with a position (4A3B90): the game's routine ignores the position and calls its loop routine (4A3980), which takes one volume for both speakers.
        pattern = hook::pattern("8B 44 24 18 8B 4C 24 10 8B 54 24 0C 50 8B 44 24 0C 51 8B 4C 24 0C 52 50 51 E8 ? ? ? ? 83 C4 14 C3"); //4A3B90
        static int (__cdecl* playLoop)(const void* owner, int sound, int pitch, int volume, int interval) = injector::GetBranchDestination(pattern.get_first(0x19), false).get();
        static int loopLevels[2]; // left and right, while playLoop plays a sound: SpeakerVolumes takes them in place of the routine's volume
        injector::MakeJMP(pattern.get_first(0), +[](const void* owner, int sound, int pitch, int volume, const int32_t* position, int interval) {
            const auto [left, right] = speakerLevels(position, volume * volume / 128); // the PlayStation counts a looping sound's volume twice
            if (!left && !right) return 0; // out of earshot: leave the voice alone, so that sources which share a voice do not silence each other
            loopLevels[0] = left;
            loopLevels[1] = right;
            playLoop(owner, sound, pitch, volume, interval);
            loopLevels[0] = loopLevels[1] = 0;
            return (left + right) / 2; // scales the sound's controller vibration
        });

        // DirectSound's volume, in hundredths of a decibel, for a share of full scale
        static auto decibels = [](double share) { return int(std::clamp(2000 * log10(share), -10000.0, 0.0)); };

        // Volume and pan of a sound effect (47E136): the PlayStation writes a looping sound's level to its sound chip as it is, and its sound library squares a one-shot's.
        pattern = hook::pattern("A1 ? ? ? ? 0F AF C1 99 81 E2 FF 00 00 00 03 C2 8B 94 24 30 01 00 00 C1 F8 08 85 D2 0F BF 04 45 ? ? ? ? 89 44 24 18"); //47E119
        static auto effectsVolume = *pattern.get_first<const int*>(1); // 24 for each step of the slider
        struct SpeakerVolumes {
            void operator()(injector::reg_pack& regs) {
                auto volume = [&](int level) {
                    const double chip = level * *effectsVolume / 256.0; // the level after the effects volume
                    return decibels(*reinterpret_cast<int*>(regs.esp + 0x138) ? chip / 256 : chip * chip / (127 * 127)); // [esp+0x138]: a looping sound
                };
                const int* levels = loopLevels[0] || loopLevels[1] ? loopLevels : reinterpret_cast<int*>(regs.esp + 0x128); // left and right: the routine's arguments, or those of playLoop's sound
                const int left = volume(levels[0]), right = volume(levels[1]);
                regs.eax = std::max<int>(left, right);
                regs.esi = right - left; // pan: how much lower the quieter speaker is
            }
        };
        injector::MakeInline<SpeakerVolumes>(pattern.get_first(0x1D), pattern.get_first(0x25));

        // Volume of the music (49AE5E): the PlayStation's amplitude is its music volume / 128, less 0.9 dB in its CD drive. EAX is 150/64 of the music volume.
        struct MusicVolume {
            void operator()(injector::reg_pack& regs) { regs.esi = decibels(regs.eax / 333.0); }
        };
        pattern = hook::pattern("83 E2 3F 03 C2 C1 F8 06 0F BF 34 45 ? ? ? ? 56 68"); //49AE56
        injector::MakeInline<MusicVolume>(pattern.get_first(8), pattern.get_first(16));
    }

    /* Restore dynamic pitch calculated by the game when playing sound effects */
    if (iniReader.ReadBoolean(INI_KEY, "AudioPitchFix", true)) {
        static bool buzzTweak = iniReader.ReadBoolean(INI_KEY, "BuzzSfxPitchTweak", true);
        pattern = hook::pattern("5F 89 2D ? ? ? ? 5E 5D 5B 81 C4 00 01 00 00 C3"); //47EDCF
        static auto levelSounds = *pattern.get_first<const int32_t*>(3);
        pattern = hook::pattern("8D 04 1B B9 ? ? ? ? 2B C8 0F BF 19"); //49E7A1
        static auto levelPitch = *pattern.get_first<const int16_t*>(4);
        pattern = hook::pattern("8D 04 80 66 8B 2C 55 ? ? ? ? 8D 04 80 8D 04 80 8D 04 80 C1 E0 04"); //47E0D5
        static auto fileRates = *pattern.get_first<const uint16_t*>(7);
        struct Frequency {
            void operator()(injector::reg_pack& regs) {
                const int* request = reinterpret_cast<int*>(regs.esp + 0x124);
                int sound = request[0], owner = request[3], pitch = request[4], looping = request[5];
                if (looping) pitch = *reinterpret_cast<int*>(regs.esp + 0x15C);
                else if (owner) pitch = *reinterpret_cast<int*>(regs.esp + 0x158);
                // Background plane noise in Final Showdown has a fixed pitch value in the table in PC version instead of the level's dynamic pitch, so needs to be set explicitly
                if (*levelSounds == 15 && sound == 87 && looping) pitch = *levelPitch;
                // Explicitly adjust pitch values for falling, jump, damage, and death sfx to match other Buzz voice sfx pitches [when enabled]
                if (buzzTweak && *levelSounds != 16 && (sound == 5 || sound == 7 || sound == 8 || sound == 10))
                    pitch = looping ? 5792 : 5376;
                // Keep the main menu sounds at their original pitch (which use different sfx from PlayStation)
                if (!*levelSounds && sound <= 3) pitch = 0;
                // Calculate the frequency [needed by DirectSound] by roughly emulating the PS1's sound behavior for the game's internally calculated pitch value
                const unsigned int precision = _controlfp(0, 0) & _MCW_PC;
                _controlfp(_PC_53, _MCW_PC); // pow of Wine builds compiled with x87 arithmetic is wrong at the game thread's 24 bits
                const double frequency = looping ? 44100.0 * (pitch >> 2) / 4096 : 44100 * pow(2, (pitch >> 3) / 192.0 - 5);
                _controlfp(precision, _MCW_PC);
                regs.ebp = pitch > 0 ? int(std::clamp(frequency, 100.0, 100000.0)) : fileRates[sound];
            }
        };
        injector::MakeInline<Frequency>(pattern.get_first(3), pattern.get_first(11));
    }
}

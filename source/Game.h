#pragma once
#include <stdint.h>

namespace Game
{
    extern uint32_t* speedMultiplier;
    extern const int32_t* demoMode;
    extern const uint8_t* buzz;
    extern const int16_t* transition;
    extern const int16_t* transitionTimer;
    extern void (__cdecl* updateGameInput)();
    using ErrorHandler = void (__cdecl*)(const char* format, ...);
    extern ErrorHandler (__cdecl* getErrorHandler)(const char* file, int line);
    constexpr uint16_t Jump = 0x4000;
}

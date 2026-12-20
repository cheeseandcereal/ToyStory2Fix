#pragma once
#define WIN32_LEAN_AND_MEAN
#define _USE_MATH_DEFINES
#pragma warning(disable: 4996) // deprecated functions such as strcpy
#include <windows.h>
#include <math.h>
#include "IniReader.h"
#include "injector/injector.hpp"
#include "injector/assembly.hpp"
#include "Hooking.Patterns.h"

inline const char INI_KEY[] = "ToyStory2Fix";

// IniReader's ReadInteger throws for a value that is not a number, such as "auto". Such a value reads as the default.
inline int ReadInteger(CIniReader& iniReader, const char* key, int defaultValue)
{
    try { return iniReader.ReadInteger(INI_KEY, key, defaultValue); }
    catch (...) { return defaultValue; }
}

namespace GameplayFixes { void Install(CIniReader& iniReader, bool enemyCoinFix); }
namespace Display { void Install(CIniReader& iniReader); }
namespace Movement { void Install(CIniReader& iniReader); }
namespace Controller { void Install(CIniReader& iniReader, bool specialPauseMenu); }
namespace Sound { void Install(CIniReader& iniReader); }

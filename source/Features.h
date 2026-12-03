#pragma once

class CIniReader;

inline char INI_KEY[] = "ToyStory2Fix";

namespace GameplayFixes { void Install(CIniReader& iniReader, bool enemyCoinFix); }
namespace Display { void Install(CIniReader& iniReader); }
namespace Movement { void Install(CIniReader& iniReader); }
namespace Controller { void Install(CIniReader& iniReader, bool specialPauseMenu); }

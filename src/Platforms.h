#pragma once

#include "io-boards/PPUCPlatforms.h"

#include <cstdint>
#include <string>

// The hardware families PinMAME emulates, by their name in io-boards.yaml.
//
// The boards are told the number and do nothing with it; ppuc asks for it
// where a family differs (general illumination, coin door buttons). So a
// family of PinMAME's needs no firmware: those io-boards' PPUCPlatforms.h does
// not name are numbered here.

#ifndef PLATFORM_STERN
#define PLATFORM_STERN 36
#endif
#ifndef PLATFORM_BALLY6803
#define PLATFORM_BALLY6803 37
#endif
#ifndef PLATFORM_NUOVA
#define PLATFORM_NUOVA 38
#endif
#ifndef PLATFORM_HANKIN
#define PLATFORM_HANKIN 39
#endif
#ifndef PLATFORM_GAMEPLAN
#define PLATFORM_GAMEPLAN 40
#endif
#ifndef PLATFORM_ATARI2
#define PLATFORM_ATARI2 41
#endif
#ifndef PLATFORM_ALVING
#define PLATFORM_ALVING 42
#endif
#ifndef PLATFORM_SPINBALL
#define PLATFORM_SPINBALL 43
#endif
#ifndef PLATFORM_TAITO
#define PLATFORM_TAITO 44
#endif
#ifndef PLATFORM_PLAYMATIC1
#define PLATFORM_PLAYMATIC1 45
#endif
// ppuc's GameOnHold.h goes by the next two numbers.
#ifndef PLATFORM_PLAYMATIC2
#define PLATFORM_PLAYMATIC2 46
#endif
#ifndef PLATFORM_PLAYMATIC4
#define PLATFORM_PLAYMATIC4 47
#endif
// And its MadeGameOn.h by these two.
#ifndef PLATFORM_ZAC1
#define PLATFORM_ZAC1 48
#endif
#ifndef PLATFORM_ZAC2
#define PLATFORM_ZAC2 49
#endif
#ifndef PLATFORM_SPIKE1
#define PLATFORM_SPIKE1 52
#endif
#ifndef PLATFORM_INDER1
#define PLATFORM_INDER1 53
#endif
// GameOnHold.h again.
#ifndef PLATFORM_INDER2
#define PLATFORM_INDER2 54
#endif
#ifndef PLATFORM_PEYPER
#define PLATFORM_PEYPER 55
#endif
// MadeGameOn.h again.
#ifndef PLATFORM_MAC
#define PLATFORM_MAC 56
#endif
#ifndef PLATFORM_CICPLAY
#define PLATFORM_CICPLAY 57
#endif
#ifndef PLATFORM_LTD3
#define PLATFORM_LTD3 58
#endif
#ifndef PLATFORM_GTS1
#define PLATFORM_GTS1 60
#endif
#ifndef PLATFORM_GTS80
#define PLATFORM_GTS80 61
#endif
#ifndef PLATFORM_GTS3
#define PLATFORM_GTS3 62
#endif

namespace ppuc {

struct PlatformName {
  const char* name;
  uint8_t platform;
};

inline constexpr PlatformName kPlatformNames[] = {
    {"WPC", PLATFORM_WPC},
    {"DE", PLATFORM_DATA_EAST},
    {"SYS3", PLATFORM_SYS3},
    {"SYS4", PLATFORM_SYS4},
    {"SYS6", PLATFORM_SYS6},
    {"SYS7", PLATFORM_SYS7},
    {"SYS11", PLATFORM_SYS11},
    {"BALLY35", PLATFORM_BALLY35},
    {"BALLY6803", PLATFORM_BALLY6803},
    {"STERN", PLATFORM_STERN},
    {"NUOVA", PLATFORM_NUOVA},
    {"HANKIN", PLATFORM_HANKIN},
    {"GAMEPLAN", PLATFORM_GAMEPLAN},
    {"ATARI2", PLATFORM_ATARI2},
    {"ALVING", PLATFORM_ALVING},
    {"SPINBALL", PLATFORM_SPINBALL},
    {"TAITO", PLATFORM_TAITO},
    {"PLAYMATIC1", PLATFORM_PLAYMATIC1},
    {"PLAYMATIC2", PLATFORM_PLAYMATIC2},
    {"PLAYMATIC4", PLATFORM_PLAYMATIC4},
    {"ZAC1", PLATFORM_ZAC1},
    {"ZAC2", PLATFORM_ZAC2},
    {"INDER1", PLATFORM_INDER1},
    {"INDER2", PLATFORM_INDER2},
    {"PEYPER", PLATFORM_PEYPER},
    {"MAC", PLATFORM_MAC},
    {"CICPLAY", PLATFORM_CICPLAY},
    {"LTD3", PLATFORM_LTD3},
    {"WHITESTAR", PLATFORM_WHITESTAR},
    {"SAM", PLATFORM_SAM},
    {"SPIKE1", PLATFORM_SPIKE1},
    {"GTS1", PLATFORM_GTS1},
    {"GTS80", PLATFORM_GTS80},
    {"GTS3", PLATFORM_GTS3},
    {"CAPCOM", PLATFORM_CAPCOM},
};

// Unknown names behave as a System 11: features like the always-on GI of
// everything but WPC must not silently disappear.
inline uint8_t PlatformFromName(const std::string& name) {
  for (const PlatformName& known : kPlatformNames) {
    if (name == known.name) return known.platform;
  }
  return PLATFORM_SYS11;
}

// Whether PinMAME numbers the platform's lamps from 0, as Gottlieb's manuals do
// from System 80 on (gts80.c, gts3.c) and Taito do Brasil's (taito.c).
// Everywhere else 0 is no lamp.
inline bool HasLampZero(uint8_t platform) {
  return platform == PLATFORM_GTS80 || platform == PLATFORM_GTS3 ||
         platform == PLATFORM_TAITO;
}

}  // namespace ppuc

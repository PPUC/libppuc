#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>

namespace ppuc {

// The names a game's io-boards.yaml may give an LED effect, and the WS2812FX
// mode each one runs on the boards.
//
// The numbers are WS2812FX's FX_MODE_* at the commit io-boards pins
// (PPUC/WS2812FX 0f9924341c6597f447f6da6af903484e7a4c349e, src/modes_esp.h).
// A board runs whatever number it is sent, so a wrong number here plays a
// different pattern without any error. When io-boards moves to another
// WS2812FX, check these against its modes_esp.h; config-tool-qt keeps the same
// list (core/model/Schema.cpp, ledEffectModes()) and tests it against the
// library itself.
inline std::optional<uint32_t> LedEffectModeByName(const std::string& name) {
  static const std::unordered_map<std::string, uint32_t> kModes = {
      {"static", 0},
      {"blink", 1},
      {"breath", 2},
      {"color_wipe", 3},
      {"scan", 13},
      {"running_lights", 18},
      {"twinkle_fade_random", 22},
      {"sparkle", 23},
      {"strobe", 26},
      {"chase_rainbow", 33},
      {"running_color", 40},
      {"running_random", 42},
      {"larson_scanner", 43},
      {"comet", 44},
      {"fireworks", 45},
      {"fire_flicker", 48},
      {"tricolor_chase", 54},
      {"twinklefox", 55},
      {"rain", 56},
      {"trifade", 64},
      {"heartbeat", 66},
      {"multi_comet", 68},
      {"flipbook", 69},
      {"popcorn", 70},
      {"oscillator", 71},
  };

  const auto it = kModes.find(name);
  if (it == kModes.end()) {
    return std::nullopt;
  }
  return it->second;
}

}  // namespace ppuc

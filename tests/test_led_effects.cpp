// Tests for the LED effect names a game's io-boards.yaml may use.
//
// A board runs the WS2812FX mode number it is sent, whatever that is, so a
// name that maps to the wrong number plays another pattern and nothing
// complains. The expected numbers are FX_MODE_* in WS2812FX's
// src/modes_esp.h at the commit io-boards pins
// (0f9924341c6597f447f6da6af903484e7a4c349e).

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "LedEffects.h"
#include "doctest.h"

TEST_CASE("LED effect names run WS2812FX's modes of that name") {
  const std::vector<std::pair<std::string, uint32_t>> modes = {
      {"static", 0},                // FX_MODE_STATIC
      {"blink", 1},                 // FX_MODE_BLINK
      {"breath", 2},                // FX_MODE_BREATH
      {"color_wipe", 3},            // FX_MODE_COLOR_WIPE
      {"scan", 13},                 // FX_MODE_SCAN
      {"running_lights", 18},       // FX_MODE_RUNNING_LIGHTS
      {"twinkle_fade_random", 22},  // FX_MODE_TWINKLE_FADE_RANDOM
      {"sparkle", 23},              // FX_MODE_SPARKLE
      {"strobe", 26},               // FX_MODE_STROBE
      {"chase_rainbow", 33},        // FX_MODE_CHASE_RAINBOW
      {"running_color", 40},        // FX_MODE_RUNNING_COLOR
      {"running_random", 42},       // FX_MODE_RUNNING_RANDOM
      {"larson_scanner", 43},       // FX_MODE_LARSON_SCANNER
      {"comet", 44},                // FX_MODE_COMET
      {"fireworks", 45},            // FX_MODE_FIREWORKS
      {"fire_flicker", 48},         // FX_MODE_FIRE_FLICKER
      {"tricolor_chase", 54},       // FX_MODE_TRICOLOR_CHASE
      {"twinklefox", 55},           // FX_MODE_TWINKLEFOX
      {"rain", 56},                 // FX_MODE_RAIN
      {"trifade", 64},              // FX_MODE_TRIFADE
      {"heartbeat", 66},            // FX_MODE_HEARTBEAT
      {"multi_comet", 68},          // FX_MODE_MULTI_COMET
      {"flipbook", 69},             // FX_MODE_FLIPBOOK
      {"popcorn", 70},              // FX_MODE_POPCORN
      {"oscillator", 71},           // FX_MODE_OSCILLATOR
  };
  for (const auto& [name, mode] : modes) {
    CAPTURE(name);
    const auto resolved = ppuc::LedEffectModeByName(name);
    REQUIRE(resolved.has_value());
    CHECK(*resolved == mode);
  }
}

TEST_CASE("an LED effect name the library does not have is unknown") {
  CHECK_FALSE(ppuc::LedEffectModeByName("rainbow_sparkle").has_value());
  CHECK_FALSE(ppuc::LedEffectModeByName("Heartbeat").has_value());
  CHECK_FALSE(ppuc::LedEffectModeByName("").has_value());
}

// Tests for lamp colors (a custom game changes an RGB insert's color).
//
// A color goes on the bus once per change, not on every call, and a lamp's
// configured color is no color of its own: saying it is the same as putting
// the configured color back.

#include "ConfigFixture.h"
#include "LampColors.h"
#include "io-boards/PPUCProtocolV2.h"

using ppuc_test::TempYaml;
using ppuc_test::ValidConfig;

namespace {

// Lamp 48 is one white LED, lamp 12 two LEDs of different colors; lamp 7 has
// none.
std::string LampConfig() {
  return ValidConfig() + R"YAML(
ledStripes:
  -
    board: 2
    port: 29
    ledType: GRB
    brightness: 128
    amount: 60
    afterGlow: 0
    lightUp: 0
    lamps:
      -
        description: 'Contraband'
        number: 48
        ledNumber: 14
        color: FFFFFF
      -
        description: 'Two colors left'
        number: 12
        ledNumber: 3
        color: 'FF0000'
      -
        description: 'Two colors right'
        number: 12
        ledNumber: 4
        color: '#00FF00'
)YAML";
}

struct Loaded {
  TempYaml file{LampConfig()};
  PPUC ppuc;
  Loaded() { ppuc.LoadConfiguration(file.path()); }
};

ppuc::v2::LampColor Color(uint16_t lamp, uint32_t rgb) {
  ppuc::v2::LampColor color;
  color.lamp = lamp;
  color.configured = false;
  color.rgb = rgb;
  return color;
}

ppuc::v2::LampColor Configured(uint16_t lamp) {
  ppuc::v2::LampColor color;
  color.lamp = lamp;
  return color;
}

}  // namespace

TEST_CASE("the configured lamp colors are known per lamp") {
  Loaded l;
  CHECK(l.ppuc.GetConfiguredLampColors(48) == std::set<uint32_t>{0xFFFFFF});
  CHECK(l.ppuc.GetConfiguredLampColors(12) ==
        std::set<uint32_t>{0xFF0000, 0x00FF00});
  CHECK(l.ppuc.GetConfiguredLampColors(7).empty());
  CHECK(l.ppuc.GetConfiguredLampColors(0).empty());
  CHECK(l.ppuc.GetConfiguredLampColors(256).empty());
}

TEST_CASE("a lamp takes a color and gives it back") {
  Loaded l;
  uint32_t rgb = 0;
  CHECK_FALSE(l.ppuc.GetLampColor(48, rgb));

  REQUIRE(l.ppuc.SetLampColor(48, 0xFF0000));
  REQUIRE(l.ppuc.GetLampColor(48, rgb));
  CHECK(rgb == 0xFF0000);

  // Its configured white is the configured color, not a color of its own.
  REQUIRE(l.ppuc.SetLampColor(48, 0xFFFFFF));
  CHECK_FALSE(l.ppuc.GetLampColor(48, rgb));

  REQUIRE(l.ppuc.SetLampColor(48, 0x00FF00));
  REQUIRE(l.ppuc.ResetLampColor(48));
  CHECK_FALSE(l.ppuc.GetLampColor(48, rgb));
}

TEST_CASE("a lamp of two colors keeps either as a color of its own") {
  Loaded l;
  uint32_t rgb = 0;
  // Red would turn the green LED red too.
  REQUIRE(l.ppuc.SetLampColor(12, 0xFF0000));
  REQUIRE(l.ppuc.GetLampColor(12, rgb));
  CHECK(rgb == 0xFF0000);
}

TEST_CASE("a lamp without an LED is refused") {
  Loaded l;
  CHECK_FALSE(l.ppuc.SetLampColor(7, 0xFF0000));
  CHECK_FALSE(l.ppuc.ResetLampColor(7));
  CHECK_FALSE(l.ppuc.SetLampColor(0, 0xFF0000));
  CHECK_FALSE(l.ppuc.SetLampColor(300, 0xFF0000));
}

TEST_CASE("a lamp color goes out once per change") {
  ppuc::LampColorTable table;
  ppuc::v2::LampColor color;
  CHECK_FALSE(table.TakeDue(color));

  CHECK(table.Set(Color(48, 0xFF0000)));
  CHECK_FALSE(table.Set(Color(48, 0xFF0000)));  // the same again
  REQUIRE(table.TakeDue(color));
  CHECK(color == Color(48, 0xFF0000));
  CHECK_FALSE(table.TakeDue(color));

  // Red, green, red: each a change.
  CHECK(table.Set(Color(48, 0x00FF00)));
  CHECK(table.Set(Color(48, 0xFF0000)));
  // Sent once, as what it is now.
  REQUIRE(table.TakeDue(color));
  CHECK(color.rgb == 0xFF0000);
  CHECK_FALSE(table.AnyDue());

  // Back to the configured color is a change...
  CHECK(table.Set(Configured(48)));
  REQUIRE(table.TakeDue(color));
  CHECK(color.configured);
  CHECK_FALSE(table.Set(Configured(48)));
  // ...but the configured color where nothing was ever set is not.
  CHECK_FALSE(table.Set(Configured(12)));
  // Black is a color, not the configured one.
  CHECK(table.Set(Color(12, 0)));
}

TEST_CASE("lamp colors go out one at a time, the longest waiting first") {
  ppuc::LampColorTable table;
  table.Set(Color(48, 0xFF0000));
  table.Set(Color(12, 0x0000FF));
  table.Set(Color(48, 0x00FF00));  // keeps its place
  ppuc::v2::LampColor color;
  REQUIRE(table.TakeDue(color));
  CHECK(color == Color(48, 0x00FF00));
  CHECK(table.AnyDue());
  REQUIRE(table.TakeDue(color));
  CHECK(color.lamp == 12);
  CHECK_FALSE(table.AnyDue());
}

TEST_CASE("after a resync every lamp that was set goes out again") {
  ppuc::LampColorTable table;
  table.Set(Color(48, 0xFF0000));
  ppuc::v2::LampColor color;
  REQUIRE(table.TakeDue(color));

  table.MarkSentDue();
  REQUIRE(table.TakeDue(color));
  CHECK(color == Color(48, 0xFF0000));
  CHECK_FALSE(table.TakeDue(color));

  // A restart of the boards forgets everything.
  table.Reset();
  table.MarkSentDue();
  CHECK_FALSE(table.AnyDue());
  CHECK(table.Get(48).configured);
}

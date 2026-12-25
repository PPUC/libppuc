// LEDs that mix their color from the levels of three lamps (`mixColors`), as a
// Star Trek LE's RGB inserts want it.

#include "ConfigFixture.h"
#include "LampColors.h"
#include "LampMixer.h"

using ppuc::LampMixer;
using ppuc_test::LoadAndCaptureError;
using ppuc_test::ValidConfig;

namespace {

struct Insert {
  LampMixer mixer;
  Insert() { mixer.Add(9000, {101, 102, 103}); }
  // The one change, or an empty one (number 0).
  LampMixer::Change Set(int r, int g, int b) {
    mixer.SetLevel(101, static_cast<uint8_t>(r));
    mixer.SetLevel(102, static_cast<uint8_t>(g));
    mixer.SetLevel(103, static_cast<uint8_t>(b));
    const auto changes = mixer.TakeChanges();
    REQUIRE(changes.size() <= 1);
    return changes.empty() ? LampMixer::Change{} : changes[0];
  }
};

std::string StringConfig(const std::string& lamps) {
  return ValidConfig() + R"YAML(
ledStripes:
  -
    board: 2
    port: 29
    ledType: GRB
    brightness: 128
    amount: 600
    afterGlow: 0
    lightUp: 0
    lamps:
)YAML" + lamps;
}

}  // namespace

TEST_CASE("an insert's levels become an on and a color") {
  Insert insert;
  LampMixer::Change change = insert.Set(255, 90, 0);
  CHECK(change.number == 9000);
  CHECK(change.on);
  CHECK(change.onChanged);
  CHECK(change.colorChanged);
  CHECK(change.rgb == 0xFF5500);  // orange, not the yellow of on and off

  change = insert.Set(255, 0, 0);
  CHECK_FALSE(change.onChanged);
  CHECK(change.rgb == 0xFF0000);
  change = insert.Set(0, 0, 0);
  CHECK(change.onChanged);
  CHECK_FALSE(change.on);
  CHECK_FALSE(change.colorChanged);
  // Lit again in the color it had.
  change = insert.Set(255, 0, 0);
  CHECK(change.on);
  CHECK_FALSE(change.colorChanged);
}

TEST_CASE("a fade is no change of color, whatever the ROM's top level is") {
  Insert dim, bright;
  CHECK(dim.Set(12, 4, 0).rgb == bright.Set(240, 80, 0).rgb);
  Insert fade;
  fade.Set(255, 128, 0);
  for (int level = 254; level > LampMixer::kDarkLevel; --level) {
    CHECK(fade.Set(level, level / 2, 0).number == 0);
  }
  // A last glimmer is dark: the LED would show it at full brightness.
  const LampMixer::Change off = fade.Set(LampMixer::kDarkLevel, 4, 0);
  CHECK(off.onChanged);
  CHECK_FALSE(off.on);
}

TEST_CASE("a level at the edge of a step does not flicker") {
  Insert insert;
  insert.Set(255, 120, 0);  // step 1
  for (int i = 0; i < 20; ++i) {
    CHECK(insert.Set(255, i % 2 ? 125 : 130, 0).number == 0);
  }
  CHECK(insert.Set(255, 160, 0).rgb == 0xFFAA00);
  CHECK(insert.Set(255, 125, 0).number == 0);
  // Off and full have no edge.
  CHECK(insert.Set(255, 255, 0).rgb == 0xFFFF00);
  CHECK(insert.Set(255, 0, 0).rgb == 0xFF0000);
}

TEST_CASE("a lamp may be in several inserts, or two channels of one") {
  LampMixer mixer;
  mixer.Add(9000, {101, 102, 103});
  mixer.Add(9001, {101, 101, 104});
  mixer.SetLevel(101, 255);
  const auto changes = mixer.TakeChanges();
  REQUIRE(changes.size() == 2);
  CHECK(changes[0].rgb == 0xFF0000);
  CHECK(changes[1].rgb == 0xFFFF00);
  mixer.Reset();
  mixer.SetLevel(101, 255);
  CHECK(mixer.TakeChanges().size() == 2);
}

TEST_CASE("the color of a dark insert waits until it lights") {
  ppuc::LampColorTable table;
  const auto set = [&](uint16_t lamp) {
    ppuc::v2::LampColor color;
    color.lamp = lamp;
    color.configured = false;
    color.rgb = 0xFF0000;
    table.Set(color);
  };
  set(1);
  set(2);
  table.SetDark(1, true);
  ppuc::v2::LampColor color;
  REQUIRE(table.TakeDue(color));
  CHECK(color.lamp == 2);
  CHECK_FALSE(table.AnyDue());
  table.SetDark(1, false);
  REQUIRE(table.TakeDue(color));
  CHECK(color.lamp == 1);
}

TEST_CASE("an insert that keeps changing does not hold back the others") {
  ppuc::LampColorTable table;
  ppuc::v2::LampColor color, out;
  color.configured = false;
  for (uint16_t lamp : {1, 2, 3}) {
    color.lamp = lamp;
    color.rgb = 1;
    table.Set(color);
  }
  std::set<uint16_t> sent;
  for (uint32_t i = 2; i < 5; ++i) {
    REQUIRE(table.TakeDue(out));
    sent.insert(out.lamp);
    color.lamp = 1;
    color.rgb = i;
    table.Set(color);
  }
  CHECK(sent == std::set<uint16_t>{1, 2, 3});
}

TEST_CASE("mixColors is for an LED that follows three lamps") {
  CHECK(LoadAndCaptureError(StringConfig(
            "      - { description: 'A', ledNumber: 1, red: 101, green: 102, "
            "blue: 303, mixColors: true }\n")) == "");
  CHECK(LoadAndCaptureError(StringConfig(
            "      - { description: 'A', ledNumber: 1, number: 5, color: "
            "FFFFFF, mixColors: true }\n"))
            .find("mixColors") != std::string::npos);
  CHECK(LoadAndCaptureError(StringConfig(
            "      - { description: 'A', ledNumber: 1, red: 101, green: 102, "
            "blue: 303, mixColors: 7 }\n")) != "");
}

TEST_CASE("a mixed insert takes one of the bus's 256 lamps, not three") {
  std::string lamps;
  for (int i = 0; i < 256; ++i) {
    const auto lamp = [&](int c) { return std::to_string(1 + 3 * i + c); };
    lamps += "      - { description: 'A', ledNumber: " + std::to_string(i) +
             ", red: " + lamp(0) + ", green: " + lamp(1) +
             ", blue: " + lamp(2) + ", mixColors: true }\n";
  }
  CHECK(LoadAndCaptureError(StringConfig(lamps)) == "");
  // A second LED of the same three lamps is the same insert.
  lamps +=
      "      - { description: 'B', ledNumber: 300, red: 1, green: 2, blue: 3, "
      "mixColors: true }\n";
  CHECK(LoadAndCaptureError(StringConfig(lamps)) == "");
  CHECK(LoadAndCaptureError(StringConfig(
            lamps + "      - { description: 'C', ledNumber: 301, number: 9999, "
                    "color: FFFFFF }\n")) != "");
}

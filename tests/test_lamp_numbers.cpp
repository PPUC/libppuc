// Lamps above 255, and LEDs that follow three lamps.
//
// A Star Trek LE has lamps up to 339, and the boards keep a lamp's number in a
// byte. libppuc gives such a lamp a free number on the bus; the numbers up to
// 255 stay what they are, so nothing changes for a game without them.

#include "ConfigFixture.h"
#include "LampNumbers.h"

using ppuc::LampNumbers;
using ppuc_test::LoadAndCaptureError;
using ppuc_test::ValidConfig;

namespace {

std::set<uint16_t> Range(int from, int to) {
  std::set<uint16_t> numbers;
  for (int n = from; n <= to; ++n) numbers.insert(static_cast<uint16_t>(n));
  return numbers;
}

bool Mentions(const std::string& text, const std::string& part) {
  return text.find(part) != std::string::npos;
}

// A string on board 2 with the lamps, flashers and GI given.
std::string StringConfig(const std::string& items) {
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
)YAML" + items;
}

const char* kWarp = R"YAML(    lamps:
      - { description: 'Warp', ledNumber: 12, red: 101, green: 102, blue: 303 }
)YAML";

}  // namespace

TEST_CASE("lamps up to 255 keep their number on the bus") {
  LampNumbers numbers;
  REQUIRE(numbers.Assign(Range(0, 255), {}));
  CHECK(numbers.Moved().empty());
  for (int n = 0; n <= 255; ++n) CHECK(numbers.OnBus(n) == n);
  // One that the game has nowhere, too.
  LampNumbers few;
  REQUIRE(few.Assign({11, 12}, {}));
  CHECK(few.OnBus(77) == 77);
  CHECK(few.OnBus(300) == 300);
}

TEST_CASE("lamps above 255 get numbers no other lamp has") {
  // The LED boards of a Star Trek LE and its matrix of 1 to 80, without the
  // lamps that would make it more than 256.
  std::set<uint16_t> lamps = Range(1, 144);
  for (uint16_t n : Range(276, 339)) lamps.insert(n);
  LampNumbers numbers;
  REQUIRE(numbers.Assign(lamps, {}));
  std::set<uint16_t> onBus;
  for (uint16_t n : lamps) {
    if (n <= 255) CHECK(numbers.OnBus(n) == n);
    CHECK(numbers.OnBus(n) <= 255);
    onBus.insert(numbers.OnBus(n));
  }
  CHECK(onBus.size() == lamps.size());
  CHECK(onBus.count(0) == 0);
}

TEST_CASE("256 lamps fit, 257 do not") {
  LampNumbers numbers;
  std::set<uint16_t> lamps = Range(100, 355);
  REQUIRE(lamps.size() == 256);
  REQUIRE(numbers.Assign(lamps, {}));
  std::set<uint16_t> onBus;
  for (uint16_t n : lamps) onBus.insert(numbers.OnBus(n));
  CHECK(onBus.size() == 256);
  CHECK(*onBus.rbegin() == 255);

  lamps.insert(356);
  CHECK_FALSE(numbers.Assign(lamps, {}));
}

TEST_CASE("a lamp on a matrix or an output never gets number 0") {
  // 1 to 254 and two more: the last one gets the 0, and it is the LED's.
  LampNumbers numbers;
  std::set<uint16_t> strings = Range(1, 254);
  strings.insert(300);
  REQUIRE(numbers.Assign(strings, {301}));
  CHECK(numbers.OnBus(301) == 255);
  CHECK(numbers.OnBus(300) == 0);
  // With none but the 0 left it is refused: the board takes 0 for no lamp.
  CHECK_FALSE(numbers.Assign(Range(1, 255), {301}));
  CHECK(numbers.Assign([] {
    auto s = Range(1, 255);
    s.insert(301);
    return s;
  }(), {}));
}

TEST_CASE("a Gottlieb's lamp 0 on a matrix gets a number the board takes") {
  LampNumbers numbers;
  REQUIRE(numbers.Assign({0, 1}, {0, 2, 3}, true));
  CHECK(numbers.OnBus(0) == 4);
  CHECK(numbers.OnBus(1) == 1);
  CHECK(numbers.OnBus(3) == 3);
  // On a string only, 0 is a number as any other.
  REQUIRE(numbers.Assign({0, 1}, {2}, true));
  CHECK(numbers.OnBus(0) == 0);
  // Elsewhere 0 is no lamp and stays.
  REQUIRE(numbers.Assign({}, {0, 2}));
  CHECK(numbers.OnBus(0) == 0);
}

TEST_CASE("a number given away is no longer the one of a lamp without an LED") {
  LampNumbers numbers;
  REQUIRE(numbers.Assign({2, 300}, {}));
  CHECK(numbers.OnBus(300) == 1);
  // An effect triggered by lamp 1, which the game has nowhere, must not start
  // with lamp 300.
  CHECK(numbers.OnBus(1) > 255);
  CHECK(numbers.OnBus(3) == 3);
}

TEST_CASE("an LED may follow three lamps") {
  CHECK(LoadAndCaptureError(StringConfig(kWarp)) == "");
  // One lamp for two channels is fine.
  CHECK(LoadAndCaptureError(StringConfig(R"YAML(    lamps:
      - { description: 'Warp', ledNumber: 12, red: 101, green: 101, blue: 103 }
)YAML")) == "");
}

TEST_CASE("an LED that follows three lamps needs all three, and nothing else") {
  const auto error = [](const std::string& fields) {
    return LoadAndCaptureError(StringConfig(
        "    lamps:\n      - { description: 'Warp', ledNumber: 12, " + fields +
        " }\n"));
  };
  CHECK(Mentions(error("red: 101, green: 102"), "blue"));
  CHECK(Mentions(error("green: 102, blue: 103"), "red"));
  CHECK(Mentions(error("red: 101, blue: 103"), "green"));
  CHECK(Mentions(error("red: 101, green: 0, blue: 103"), "0 is not a lamp"));
  CHECK(Mentions(error("red: 101, green: 102, blue: 103, number: 104"),
                 "'number'"));
  CHECK(Mentions(error("red: 101, green: 102, blue: 103, color: FFFFFF"),
                 "'color'"));
  CHECK(Mentions(error("red: 101, green: 102, blue: 70000"), "above 65535"));
}

TEST_CASE("nothing else lights an LED that follows three lamps") {
  for (const char* other :
       {"      - { description: 'Other', ledNumber: 12, number: 5, color: FF0000 "
        "}\n",
        "      - { description: 'Other', ledNumber: 12, red: 1, green: 2, blue: "
        "3 }\n",
        "    flashers:\n      - { description: 'Other', ledNumber: 12, number: "
        "5, color: FF0000 }\n",
        "    gi:\n      - { description: 'Other', ledNumber: 12, number: 1, "
        "color: FF0000 }\n"}) {
    CHECK(Mentions(LoadAndCaptureError(StringConfig(std::string(kWarp) + other)),
                   "follows three lamps"));
  }
  CHECK(LoadAndCaptureError(StringConfig(std::string(kWarp) + R"YAML(
      - { description: 'Other', ledNumber: 13, number: 5, color: FF0000 }
)YAML")) == "");
}

TEST_CASE("three lamps are a color, not lamps with a color to set") {
  ppuc_test::TempYaml file(StringConfig(std::string(kWarp) + R"YAML(
      - { description: 'Alone', ledNumber: 13, number: 303, color: FFFFFF }
)YAML"));
  PPUC ppuc;
  ppuc.LoadConfiguration(file.path());
  CHECK(ppuc.GetConfiguredLampColors(101).empty());
  CHECK_FALSE(ppuc.SetLampColor(101, 0xFF0000));
  // Lamp 303 is the blue of one LED and has another to itself.
  CHECK(ppuc.GetConfiguredLampColors(303) == std::set<uint32_t>{0xFFFFFF});
  CHECK(ppuc.SetLampColor(303, 0xFF0000));
}

TEST_CASE("a game with more lamps than the bus has room for is refused") {
  std::string items = "    lamps:\n";
  for (int i = 0; i < 86; ++i) {
    items += "      - { description: 'L', ledNumber: " + std::to_string(i) +
             ", red: " + std::to_string(3 * i + 101) +
             ", green: " + std::to_string(3 * i + 102) +
             ", blue: " + std::to_string(3 * i + 103) + " }\n";
  }
  const std::string error = LoadAndCaptureError(StringConfig(items));
  CHECK(Mentions(error, "258 lamps"));
  CHECK(Mentions(error, "256"));
}

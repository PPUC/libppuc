// Tests for pwmOutput.inhibitSwitch.
//
// A switch that inhibits one output's fast-flip, as the tilt switch inhibits
// every one: a game switches its pop bumpers off for a mode and leaves the
// flippers and slings alone. The board only ever sees it as a bit in the
// switch bitmap, so an inhibit switch nobody declared is a jet that stays live
// without a word - that is refused here, not discovered on the playfield.

#include "ConfigFixture.h"

using ppuc_test::CaptureStdout;
using ppuc_test::LoadAndCaptureError;
using ppuc_test::LoadAndCaptureStdout;
using ppuc_test::TempYaml;

namespace {

// Two real boards, a virtual one the host owns with switch 251 ("Jets off"),
// and a jet on board 2 fired by switch 13 on board 1.
std::string JetConfig(const std::string& jetExtra,
                      const std::string& jetsOffBoard = "3") {
  return R"YAML(
ppucVersion: 1
rom: testrom
serialPort: dummy
platform: WPC
debug: false
coinDoorClosedSwitch: 22
gameOnSolenoid: 19
boards:
  -
    number: 1
    pollEvents: true
  -
    number: 2
    pollEvents: false
  -
    number: 3
    pollEvents: false
    virtual: true
switches:
  -
    description: 'START BUTTON'
    number: 11
    board: 1
    port: 3
    debounce: 5
    debounceMode: standard
  -
    description: 'LEFT JET'
    number: 13
    board: 1
    port: 4
    debounce: 10
    debounceMode: fastFlip
  -
    description: 'JETS OFF (host-owned)'
    number: 251
    board: )YAML" + jetsOffBoard + R"YAML(
    port: 5
    debounce: 0
    debounceMode: standard
pwmOutput:
  -
    description: 'Left Jet'
    board: 2
    port: 17
    number: 11
    power: 192
    minPulseTime: 30
    maxPulseTime: 150
    holdPower: 0
    holdPowerActivationTime: 0
    fastFlipSwitch: 13
    type: coil
)YAML" + jetExtra;
}

uint8_t InhibitSwitchOf(const std::string& yaml, uint16_t coil) {
  TempYaml file(yaml);
  uint8_t inhibit = 0;
  CaptureStdout([&] {
    PPUC ppuc;
    ppuc.LoadConfiguration(file.path());
    inhibit = ppuc.GetInhibitSwitch(coil);
  });
  return inhibit;
}

}  // namespace

TEST_CASE("inhibitSwitch is optional") {
  const auto yaml = JetConfig("");
  REQUIRE(LoadAndCaptureError(yaml).empty());
  CHECK(InhibitSwitchOf(yaml, 11) == 0);
}

TEST_CASE("a declared host-owned inhibit switch is accepted") {
  const auto yaml = JetConfig("    inhibitSwitch: 251\n");
  REQUIRE(LoadAndCaptureError(yaml).empty());
  CHECK(InhibitSwitchOf(yaml, 11) == 251);
  CHECK(LoadAndCaptureStdout(yaml).find("inhibitSwitch") == std::string::npos);
}

TEST_CASE("inhibitSwitch must be a switch number") {
  const auto error = LoadAndCaptureError(JetConfig("    inhibitSwitch: jets\n"));
  CHECK(error.find("inhibitSwitch") != std::string::npos);
}

TEST_CASE("an undeclared inhibit switch is refused") {
  // The boards would never see it close, and the jet would stay live.
  const auto error = LoadAndCaptureError(JetConfig("    inhibitSwitch: 252\n"));
  CHECK(error.find("inhibitSwitch 252 is not a configured switch") !=
        std::string::npos);
}

TEST_CASE("an inhibit switch needs a fast-flip switch to inhibit") {
  auto yaml = JetConfig("    inhibitSwitch: 251\n");
  const std::string from = "    fastFlipSwitch: 13\n";
  yaml.replace(yaml.find(from), from.size(), "    fastFlipSwitch: 0\n");
  const auto error = LoadAndCaptureError(yaml);
  CHECK(error.find("needs a fastFlipSwitch") != std::string::npos);
}

TEST_CASE("an inhibit switch cannot be the output's own switch") {
  const auto error = LoadAndCaptureError(JetConfig("    inhibitSwitch: 13\n"));
  CHECK(error.find("own fastFlipSwitch") != std::string::npos);
}

TEST_CASE("an inhibit switch on a wired board is accepted with a warning") {
  // It works, but then it is not the host that decides.
  const auto yaml = JetConfig("    inhibitSwitch: 251\n", "1");
  REQUIRE(LoadAndCaptureError(yaml).empty());
  CHECK(LoadAndCaptureStdout(yaml).find("not virtual") != std::string::npos);
}

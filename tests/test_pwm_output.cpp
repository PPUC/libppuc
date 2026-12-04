// Tests for pwmOutput validation.
//
// pwmOutput describes the coils, flashers and lamps the boards drive, so a
// configuration mistake here has physical consequences. The fields that govern
// thermal protection (minPulseTime, maxPulseTime, holdPower,
// holdPowerActivationTime) are all validated as *present*; whether their
// *values* are safe is a separate question, covered at the end of this file.

#include "ConfigFixture.h"

using ppuc_test::LoadAndCaptureError;
using ppuc_test::LoadAndCaptureStdout;
using ppuc_test::ValidConfig;

namespace {

// A pwmOutput entry with every required field. Individual tests strip one
// field so a failure names the field that was removed.
std::string PwmBlock() {
  return R"YAML(
pwmOutput:
  -
    description: 'Outhole Kicker'
    board: 2
    port: 17
    number: 7
    power: 255
    minPulseTime: 20
    maxPulseTime: 120
    holdPower: 0
    holdPowerActivationTime: 0
    fastFlipSwitch: 0
    type: solenoid
    ballSearch: true
)YAML";
}

std::string WithPwm() { return ValidConfig() + PwmBlock(); }

// Removes `key: value` from the pwmOutput entry.
std::string WithoutField(const std::string& key) {
  const auto yaml = WithPwm();
  const auto needle = "\n    " + key + ":";
  const auto pos = yaml.find(needle);
  REQUIRE_MESSAGE(pos != std::string::npos,
                  "field not present in PwmBlock(): " << key);
  const auto lineEnd = yaml.find('\n', pos + 1);
  std::string result = yaml;
  result.erase(pos, lineEnd - pos);
  return result;
}

}  // namespace

TEST_CASE("a complete pwmOutput entry is accepted") {
  CHECK(LoadAndCaptureError(WithPwm()).empty());
}

TEST_CASE("every required pwmOutput field is enforced") {
  // Driven from the validator's own list. If a field is added to or removed
  // from the required set, this test is where that shows up.
  for (const char* field :
       {"description", "board", "port", "number", "power", "minPulseTime",
        "maxPulseTime", "holdPower", "holdPowerActivationTime",
        "fastFlipSwitch", "type"}) {
    CAPTURE(field);
    const auto error = LoadAndCaptureError(WithoutField(field));
    CHECK_FALSE(error.empty());
    CHECK_MESSAGE(error.find(field) != std::string::npos,
                  "the error should name the missing field");
  }
}

TEST_CASE("ballSearch is optional") {
  CHECK(LoadAndCaptureError(WithoutField("ballSearch")).empty());
}

TEST_CASE("a pwmOutput entry must be a map, not a scalar") {
  auto yaml = ValidConfig();
  yaml += "pwmOutput:\n  - notAMap\n";
  const auto error = LoadAndCaptureError(yaml);
  CHECK_FALSE(error.empty());
  CHECK(error.find("pwmOutput") != std::string::npos);
}

TEST_CASE("pwmOutput itself is optional") {
  // A machine with no PWM outputs at all is a valid, if unusual, config.
  CHECK(LoadAndCaptureError(ValidConfig()).empty());
}

// ---------------------------------------------------------------------------
// Thermal protection: current behaviour, and the known gap
// ---------------------------------------------------------------------------

TEST_CASE("a solenoid with a max pulse time is accepted") {
  CHECK(LoadAndCaptureError(WithPwm()).empty());
}

TEST_CASE("a solenoid relying on hold power is accepted") {
  // maxPulseTime 0 is correct here: holdPower drops the duty cycle to a
  // current the coil can dissipate indefinitely, so unlimited on-time is safe.
  //
  // holdPowerActivationTime matters as much as holdPower. PwmDevices only
  // reduces power when `holdPowerActivationTime > 0`, so a hold power with an
  // activation time of 0 never engages and protects nothing. This test used to
  // set only holdPower and describe the result as safe; it was not.
  auto yaml = WithPwm();
  const auto pos = yaml.find("    maxPulseTime: 120");
  REQUIRE(pos != std::string::npos);
  yaml.replace(pos, std::string("    maxPulseTime: 120").size(),
               "    maxPulseTime: 0");
  const auto hp = yaml.find("    holdPower: 0");
  REQUIRE(hp != std::string::npos);
  yaml.replace(hp, std::string("    holdPower: 0").size(),
               "    holdPower: 40");
  const auto hpat = yaml.find("    holdPowerActivationTime: 0");
  REQUIRE(hpat != std::string::npos);
  yaml.replace(hpat, std::string("    holdPowerActivationTime: 0").size(),
               "    holdPowerActivationTime: 30");

  CHECK(LoadAndCaptureError(yaml).empty());
}

// --- thermal protection (STABILIZATION_PLAN.md 2.2) --------------------------
//
// A solenoid needs at least one of: maxPulseTime, hold power, its own hold
// winding declared with dualWinding, or being a hold winding itself
// (holdWinding). With none of them, nothing bounds how long the coil stays
// energised.
//
// These warn rather than reject, for one release: every existing game config
// predates dualWinding, so a correctly wired dual-wound flipper currently
// looks exactly like an unprotected kicker. See the note in
// WarnAboutUnprotectedSolenoids().

namespace {

// Replaces `key: <old>` with `key: <new>` in the pwmOutput entry.
std::string WithFieldValue(std::string yaml, const std::string& line,
                           const std::string& replacement) {
  const auto pos = yaml.find(line);
  REQUIRE_MESSAGE(pos != std::string::npos, "fixture no longer contains " << line);
  yaml.replace(pos, line.size(), replacement);
  return yaml;
}

// The fixture coil, stripped of every protection mechanism.
std::string UnprotectedCoil() {
  return WithFieldValue(WithPwm(), "    maxPulseTime: 120",
                        "    maxPulseTime: 0");
}

}  // namespace

TEST_CASE("a solenoid with no thermal protection is warned about") {
  const auto output = LoadAndCaptureStdout(UnprotectedCoil());

  CHECK(output.find("WARNING") != std::string::npos);
  CHECK(output.find("no thermal protection") != std::string::npos);
  // The operator has to be able to find the offending entry.
  CHECK(output.find("Outhole Kicker") != std::string::npos);
  CHECK(output.find("pwmOutput[0]") != std::string::npos);
}

TEST_CASE("an unprotected solenoid is still accepted, for now") {
  // Deliberate: warn for one release, then error. Existing configs predate
  // dualWinding and refusing to start the machine over that costs more than
  // it protects.
  CHECK(LoadAndCaptureError(UnprotectedCoil()).empty());
}

TEST_CASE("maxPulseTime alone counts as protection") {
  CHECK(LoadAndCaptureStdout(WithPwm()).find("no thermal protection") ==
        std::string::npos);
}

TEST_CASE("hold power counts as protection") {
  auto yaml = UnprotectedCoil();
  yaml = WithFieldValue(yaml, "    holdPower: 0", "    holdPower: 64");
  yaml = WithFieldValue(yaml, "    holdPowerActivationTime: 0",
                        "    holdPowerActivationTime: 30");

  CHECK(LoadAndCaptureStdout(yaml).find("no thermal protection") ==
        std::string::npos);
}

TEST_CASE("hold power without an activation time does not count") {
  // A hold power that never engages protects nothing.
  auto yaml = WithFieldValue(UnprotectedCoil(), "    holdPower: 0",
                             "    holdPower: 64");

  CHECK(LoadAndCaptureStdout(yaml).find("no thermal protection") !=
        std::string::npos);
}

TEST_CASE("dualWinding counts as protection") {
  // A dual-wound flipper with an EOS contact holding on its own winding is
  // correct with maxPulseTime 0. This is the case the configuration could not
  // express before.
  const auto yaml = UnprotectedCoil() + "    dualWinding: true\n";

  CHECK(LoadAndCaptureStdout(yaml).find("no thermal protection") ==
        std::string::npos);
}

TEST_CASE("dualWinding false does not count as protection") {
  const auto yaml = UnprotectedCoil() + "    dualWinding: false\n";

  CHECK(LoadAndCaptureStdout(yaml).find("no thermal protection") !=
        std::string::npos);
}

TEST_CASE("an eosSwitch is reported and ignored") {
  // It never reached a board. The EOS that cuts a winding is a stop switch,
  // and a game exported with its EOS only in eosSwitch has no EOS at all.
  const auto yaml =
      UnprotectedCoil() + "    dualWinding: true\n    eosSwitch: 42\n";

  CHECK(LoadAndCaptureError(yaml).empty());
  const auto output = LoadAndCaptureStdout(yaml);
  CHECK(output.find("'eosSwitch', which is not used") != std::string::npos);
  CHECK(output.find("stopSwitches") != std::string::npos);
}

TEST_CASE("a dualWinding coil with stopSwitches is refused") {
  // The board would cut the one output it has at the end of every stroke.
  const auto yaml =
      UnprotectedCoil() + "    dualWinding: true\n    stopSwitches: [5]\n";

  const auto error = LoadAndCaptureError(yaml);
  CHECK(error.find("dualWinding coil cannot have stopSwitches") !=
        std::string::npos);
}

TEST_CASE("dualWinding must be a boolean") {
  const auto yaml = UnprotectedCoil() + "    dualWinding: maybe\n";

  const auto error = LoadAndCaptureError(yaml);
  CHECK(error.find("dualWinding") != std::string::npos);
}

TEST_CASE("holdWinding counts as protection") {
  // A WPC Fliptronic flipper is two outputs: the CPU drives a power winding
  // and a hold winding separately. The hold winding is wound to sit energised
  // for as long as the player holds the button, so bounding it with a
  // maxPulseTime would drop the flipper mid-game. It is correct with no bound
  // at all, which nothing could express before.
  const auto yaml = UnprotectedCoil() + "    holdWinding: true\n";

  CHECK(LoadAndCaptureStdout(yaml).find("no thermal protection") ==
        std::string::npos);
}

TEST_CASE("holdWinding false does not count as protection") {
  const auto yaml = UnprotectedCoil() + "    holdWinding: false\n";

  CHECK(LoadAndCaptureStdout(yaml).find("no thermal protection") !=
        std::string::npos);
}

TEST_CASE("holdWinding must be a boolean") {
  const auto yaml = UnprotectedCoil() + "    holdWinding: sometimes\n";

  const auto error = LoadAndCaptureError(yaml);
  CHECK(error.find("holdWinding") != std::string::npos);
}

TEST_CASE("the warning names holdWinding as a way out") {
  // Whoever reads the warning has to be able to act on it. A Fliptronic hold
  // winding is the one case where every other remedy it suggests is wrong.
  const auto output = LoadAndCaptureStdout(UnprotectedCoil());

  CHECK(output.find("holdWinding") != std::string::npos);
}

TEST_CASE("a power winding still needs its own bound") {
  // holdWinding exempts the hold output, not its partner. The power winding
  // burns exactly like any other coil.
  const auto yaml = UnprotectedCoil() + "    holdWinding: false\n";

  CHECK(LoadAndCaptureStdout(yaml).find("no thermal protection") !=
        std::string::npos);
}

// --- stop switches -----------------------------------------------------------
//
// A switch that cuts an output when it closes, the opposite polarity to
// fastFlipSwitch. A flipper's EOS, or the switch at each end of a motor's
// travel. Two per output is what the firmware stores, so a third has to be
// refused here rather than silently dropped on the board.

TEST_CASE("ignoreGameOn must be a boolean") {
  const auto yaml = UnprotectedCoil() + "    ignoreGameOn: sometimes\n";

  const auto error = LoadAndCaptureError(yaml);
  CHECK(error.find("ignoreGameOn") != std::string::npos);
}

TEST_CASE("ignoreGameOn is not thermal protection") {
  // It says when the output may run, not for how long.
  const auto yaml = UnprotectedCoil() + "    ignoreGameOn: true\n";

  CHECK(LoadAndCaptureStdout(yaml).find("no thermal protection") !=
        std::string::npos);
}

TEST_CASE("romSpeed must be a boolean") {
  const auto yaml = UnprotectedCoil() + "    romSpeed: sometimes\n";

  const auto error = LoadAndCaptureError(yaml);
  CHECK(error.find("romSpeed") != std::string::npos);
}

TEST_CASE("romSpeed is refused on a coil") {
  const auto yaml = UnprotectedCoil() + "    romSpeed: true\n";

  const auto error = LoadAndCaptureError(yaml);
  CHECK(error.find("only for a motor") != std::string::npos);
}

TEST_CASE("stopSwitches is optional") {
  CHECK(LoadAndCaptureError(WithPwm()).empty());
}

TEST_CASE("one stop switch is accepted") {
  const auto yaml = UnprotectedCoil() + "    stopSwitches:\n      - 200\n";

  CHECK(LoadAndCaptureError(yaml).empty());
}

TEST_CASE("two stop switches are accepted") {
  // A motor has one at each end of its travel.
  const auto yaml =
      UnprotectedCoil() + "    stopSwitches:\n      - 76\n      - 77\n";

  CHECK(LoadAndCaptureError(yaml).empty());
}

TEST_CASE("a third stop switch is refused rather than dropped") {
  // The board stores two. A third that is quietly ignored is a stop that does
  // not happen, and nothing would say so.
  const auto yaml =
      UnprotectedCoil() + "    stopSwitches:\n      - 76\n      - 77\n      - 78\n";

  const auto error = LoadAndCaptureError(yaml);
  CHECK(error.find("stopSwitches") != std::string::npos);
  CHECK(error.find("at most 2") != std::string::npos);
}

TEST_CASE("stopSwitches must be a list") {
  const auto yaml = UnprotectedCoil() + "    stopSwitches: 76\n";

  const auto error = LoadAndCaptureError(yaml);
  CHECK(error.find("stopSwitches") != std::string::npos);
}

TEST_CASE("a stop switch must be a number") {
  const auto yaml = UnprotectedCoil() + "    stopSwitches:\n      - left\n";

  const auto error = LoadAndCaptureError(yaml);
  CHECK(error.find("stopSwitches[0]") != std::string::npos);
}

TEST_CASE("a stop switch does not count as thermal protection") {
  // Deliberate. A stop switch is a mechanism that can fail - unplugged,
  // misadjusted, or the assembly never reaching it - and WPC itself paired one
  // with a timeout rather than trusting it alone.
  const auto yaml = UnprotectedCoil() + "    stopSwitches:\n      - 200\n";

  CHECK(LoadAndCaptureStdout(yaml).find("no thermal protection") !=
        std::string::npos);
}

TEST_CASE("a lamp is not warned about") {
  // A lamp output is meant to sit on indefinitely. It is the one exemption.
  const auto yaml =
      WithFieldValue(UnprotectedCoil(), "    type: solenoid", "    type: lamp");

  CHECK(LoadAndCaptureStdout(yaml).find("no thermal protection") ==
        std::string::npos);
}

TEST_CASE("a flasher on a PWM output is warned about") {
  // A flasher driven from a PWM output is an incandescent bulb behind a
  // driver transistor. Held on, it cooks the bulb and its socket.
  const auto yaml = WithFieldValue(UnprotectedCoil(), "    type: solenoid",
                                   "    type: flasher");

  // The board cuts it after a second without a maxPulseTime (io-boards
  // 0.5.12); the warning says so rather than the coil's advice.
  const auto out = LoadAndCaptureStdout(yaml);
  CHECK(out.find("is a flasher bulb with no maxPulseTime; the board cuts it "
                 "after 1000 ms") != std::string::npos);
  CHECK(out.find("no thermal protection") == std::string::npos);
}

TEST_CASE("a flasher with a maxPulseTime is not warned about") {
  const auto yaml = WithFieldValue(WithPwm(), "    type: solenoid",
                                   "    type: flasher");
  CHECK(LoadAndCaptureStdout(yaml).find("flasher bulb") == std::string::npos);
}

TEST_CASE("a WS2812 flasher is not a pwmOutput entry at all") {
  // The distinction that makes warning about every PWM flasher safe: an
  // addressable-LED flasher is a role inside a ledStripes entry, so it never
  // reaches the thermal rule. If that ever changes, this test is where it
  // shows up - a WS2812 flasher needs no pulse bound.
  const auto yaml = ValidConfig() + R"YAML(
ledStripes:
  -
    board: 2
    port: 29
    ledType: GRB
    brightness: 128
    amount: 60
    afterGlow: 0
    lightUp: 0
    segments:
      -
        number: 1
        from: 0
        to: 59
)YAML";

  CHECK(LoadAndCaptureError(yaml).empty());
  CHECK(LoadAndCaptureStdout(yaml).find("no thermal protection") ==
        std::string::npos);
}

TEST_CASE("an unrecognised device type is treated as needing protection") {
  // ResolvePwmType falls back to solenoid for anything it does not know, and
  // the safe default for an unknown load is to assume it can burn.
  const auto yaml = WithFieldValue(UnprotectedCoil(), "    type: solenoid",
                                   "    type: somethingNew");

  CHECK(LoadAndCaptureStdout(yaml).find("no thermal protection") !=
        std::string::npos);
}

TEST_CASE("a motor is warned about like a solenoid") {
  // Motors move mass and have end-of-stroke contacts; an unbounded pulse is
  // the same class of problem.
  const auto yaml = WithFieldValue(UnprotectedCoil(), "    type: solenoid",
                                   "    type: motor");

  CHECK(LoadAndCaptureStdout(yaml).find("no thermal protection") !=
        std::string::npos);
}

TEST_CASE("a shaker is warned about, without advice that does nothing") {
  // The effects engine drives it; maxPulseTime does not bound it.
  const auto yaml = WithFieldValue(UnprotectedCoil(), "    type: solenoid",
                                   "    type: shaker");

  const auto out = LoadAndCaptureStdout(yaml);
  CHECK(out.find("is a shaker") != std::string::npos);
  CHECK(out.find("maxPulseTime does not apply") != std::string::npos);
}

// coolDownTime: how long the board keeps a solenoid or motor off after every
// activation (io-boards CONFIG_TOPIC_COOL_DOWN_TIME, firmware 0.5.12).

TEST_CASE("coolDownTime is optional") {
  CHECK(LoadAndCaptureError(WithPwm()).empty());
}

TEST_CASE("a solenoid and a motor take a cool-down") {
  CHECK(LoadAndCaptureError(WithPwm() + "    coolDownTime: 1000\n").empty());
  const auto motor = WithFieldValue(WithPwm(), "    type: solenoid",
                                    "    type: motor");
  CHECK(LoadAndCaptureError(motor + "    coolDownTime: 500\n").empty());
}

TEST_CASE("a coil as the config tool writes it takes a cool-down") {
  // config-tool-qt writes every coil as `type: coil`, a solenoid to the board.
  const auto coil = WithFieldValue(WithPwm(), "    type: solenoid",
                                   "    type: coil");
  CHECK(LoadAndCaptureError(coil + "    coolDownTime: 500\n").empty());
}

TEST_CASE("coolDownTime must be a number of milliseconds") {
  const auto error =
      LoadAndCaptureError(WithPwm() + "    coolDownTime: soon\n");
  CHECK(error.find("coolDownTime") != std::string::npos);
}

TEST_CASE("coolDownTime above 65535 ms is refused rather than cut") {
  const auto error =
      LoadAndCaptureError(WithPwm() + "    coolDownTime: 70000\n");
  CHECK(error.find("more than 65535 ms") != std::string::npos);
}

TEST_CASE("coolDownTime is refused on a lamp") {
  const auto lamp = WithFieldValue(WithPwm(), "    type: solenoid",
                                   "    type: lamp");
  const auto error = LoadAndCaptureError(lamp + "    coolDownTime: 100\n");
  CHECK(error.find("only for a solenoid or a motor") != std::string::npos);
}

TEST_CASE("coolDownTime is refused on a flipper winding") {
  // A fast-flip coil with no maximum pulse time holds while its button is
  // down: a flipper. The board would ignore the next press.
  const auto flipper = WithFieldValue(UnprotectedCoil(), "    fastFlipSwitch: 0",
                                      "    fastFlipSwitch: 112");
  const auto error = LoadAndCaptureError(flipper + "    coolDownTime: 100\n");
  CHECK(error.find("flipper winding") != std::string::npos);
}

TEST_CASE("a cool-down of 0 is no cool-down, also on a flipper") {
  const auto flipper = WithFieldValue(UnprotectedCoil(), "    fastFlipSwitch: 0",
                                      "    fastFlipSwitch: 112");
  CHECK(LoadAndCaptureError(flipper + "    coolDownTime: 0\n").empty());
}

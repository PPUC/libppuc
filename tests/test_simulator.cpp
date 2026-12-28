// libppuc against the board simulator: the configuration upload, the session,
// the output frames and the switch chain, end to end with the firmware of the
// pinned io-boards (io-boards docs/SIMULATOR.md). No ROM, no hardware.
//
// Needs PPUC_IO_SIM (see SimulatorFixture.h); skipped without it.

#include "ConfigFixture.h"
#include "SimulatorFixture.h"
#include "io-boards/Event.h"
#include "io-boards/PPUCProtocolV2.h"

#ifndef _WIN32

#include <algorithm>
#include <memory>
#include <set>

using ppuc_test::Simulator;
using ppuc_test::SimValue;
using ppuc_test::TempYaml;

namespace {

// Two boards: an IO_16_8_1 with the coils and an Opto_16 with the coin door
// and a sling's switch, so the sling's fast flip crosses boards.
std::string GameYaml(const std::string& port) {
  return R"YAML(
ppucVersion: 1
rom: simtest
serialPort: )YAML" +
         port +
         R"YAML(
platform: WPC
debug: false
coinDoorClosedSwitch: 22
gameOnSolenoid: 25
boards:
  -
    number: 1
    type: IO_16_8_1
    pollEvents: true
  -
    number: 2
    type: Opto_16
    pollEvents: true
switches:
  -
    description: 'START BUTTON'
    number: 11
    board: 1
    port: 3
    debounce: 5
    debounceMode: standard
    button: true
  -
    description: 'COIN DOOR CLOSED'
    number: 22
    board: 2
    port: 3
    debounce: 5
    debounceMode: standard
  -
    description: 'LEFT SLING'
    number: 30
    board: 2
    port: 4
    debounce: 2
    debounceMode: standard
pwmOutput:
  -
    description: 'Outhole Kicker'
    board: 1
    port: 19
    number: 7
    power: 255
    minPulseTime: 20
    maxPulseTime: 120
    holdPower: 0
    holdPowerActivationTime: 0
    fastFlipSwitch: 0
    type: solenoid
  -
    description: 'Left Sling'
    board: 1
    port: 20
    number: 8
    power: 255
    minPulseTime: 0
    maxPulseTime: 40
    holdPower: 0
    holdPowerActivationTime: 0
    fastFlipSwitch: 30
    coolDownTime: 100
    type: solenoid
  -
    description: 'Game On'
    board: 1
    port: 21
    number: 25
    power: 255
    minPulseTime: 0
    maxPulseTime: 0
    holdPower: 0
    holdPowerActivationTime: 0
    fastFlipSwitch: 0
    holdWinding: true
    type: solenoid
)YAML";
}

bool IsPin(const std::string& line, int board, int pin) {
  return SimValue(line, "ev") == "pin" &&
         SimValue(line, "board") == std::to_string(board) &&
         SimValue(line, "pin") == std::to_string(pin);
}

// The simulator's events since `mark`, for a failed check to show.
std::string Tail(Simulator& sim, size_t mark) {
  std::string out;
  const auto lines = sim.Lines();
  for (size_t i = mark; i < lines.size(); i++) {
    if (lines[i].find("\"ev\":\"bus\"") != std::string::npos) continue;
    out += lines[i] + "\n";
  }
  return out;
}

bool WaitForSwitch(PPUC& ppuc, int number, int state, int timeoutMs) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
  while (std::chrono::steady_clock::now() < deadline) {
    while (PPUCSwitchState* s = ppuc.GetNextSwitchState()) {
      const bool match = s->number == number && s->state == state;
      delete s;
      if (match) return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return false;
}

}  // namespace

TEST_CASE("simulator: config upload, coils and switches through libppuc") {
  if (ppuc_test::SimulatorDir().empty()) {
    MESSAGE("PPUC_IO_SIM not set: board simulator tests skipped");
    return;
  }

  // The simulator reads only the boards: section.
  TempYaml boards(GameYaml("unused"));
  Simulator sim(boards.path());
  TempYaml game(GameYaml(sim.Port()));

  auto ppuc = std::make_unique<PPUC>();
  ppuc_test::CaptureStdout([&] { ppuc->LoadConfiguration(game.path()); });
  bool connected = false;
  ppuc_test::CaptureStdout([&] { connected = ppuc->Connect(); });
  REQUIRE_MESSAGE(connected, "PPUC::Connect() against the simulator failed");
  CHECK_FALSE(ppuc->IsBoardVirtualized(1));
  CHECK_FALSE(ppuc->IsBoardVirtualized(2));
  ppuc->StartUpdates();

  SUBCASE("every board acknowledged its configuration") {
    // The wiring events are what the boards were told.
    CHECK_FALSE(sim.WaitFor(
                       [](const std::string& l) {
                         return SimValue(l, "ev") == "wiring" &&
                                SimValue(l, "board") == "1" &&
                                l.find("\"number\":8,\"role\":\"solenoid\"") !=
                                    std::string::npos;
                       },
                       3000)
                    .empty());
    CHECK(sim.WaitFor(
                 [](const std::string& l) {
                   return SimValue(l, "kind") == "configRefused";
                 },
                 200)
              .empty());
  }

  SUBCASE("a switch on a simulated board reaches the host") {
    sim.Switch(11, true);
    CHECK(WaitForSwitch(*ppuc, 11, 1, 2000));
    sim.Switch(11, false);
    CHECK(WaitForSwitch(*ppuc, 11, 0, 2000));
  }

  SUBCASE("the board bounds a coil the host leaves on") {
    sim.Switch(22, true);  // coin door closed: outputs allowed
    REQUIRE(WaitForSwitch(*ppuc, 22, 1, 2000));
    ppuc->SetSolenoidState(25, 1);  // game on
    const size_t mark = sim.Mark();
    ppuc->SetSolenoidState(7, 1);
    const std::string on = sim.WaitFor(
        [](const std::string& l) {
          return IsPin(l, 1, 19) && SimValue(l, "value") != "0";
        },
        2000, mark);
    REQUIRE_FALSE(on.empty());
    CHECK(SimValue(on, "number") == "7");
    const std::string off = sim.WaitFor(
        [](const std::string& l) {
          return IsPin(l, 1, 19) && SimValue(l, "value") == "0";
        },
        2000, mark);
    REQUIRE_FALSE(off.empty());
    // maxPulseTime 120, though the host still asks for it.
    const int onMs = std::atoi(SimValue(off, "onMs").c_str());
    CHECK(onMs >= 110);
    CHECK(onMs <= 160);
    ppuc->SetSolenoidState(7, 0);
  }

  SUBCASE("a sling fires from a switch on another board") {
    sim.Switch(22, true);
    REQUIRE(WaitForSwitch(*ppuc, 22, 1, 2000));
    // Game on, and seen on the board, before the sling is hit.
    const size_t gameOn = sim.Mark();
    ppuc->SetSolenoidState(25, 1);
    REQUIRE_FALSE(sim.WaitFor(
                         [](const std::string& l) {
                           return IsPin(l, 1, 21) &&
                                  SimValue(l, "value") != "0";
                         },
                         3000, gameOn)
                      .empty());
    const size_t mark = sim.Mark();
    sim.PulseSwitch(30, 15);
    const std::string off = sim.WaitFor(
        [](const std::string& l) {
          return IsPin(l, 1, 20) && SimValue(l, "value") == "0" &&
                 !SimValue(l, "onMs").empty();
        },
        2000, mark);
    REQUIRE_MESSAGE(!off.empty(), Tail(sim, mark));
    // A kick lasts FAST_SWITCH_KICK_DEFAULT_MS (30) without a minPulseTime,
    // capped by maxPulseTime 40.
    const int onMs = std::atoi(SimValue(off, "onMs").c_str());
    CHECK(onMs >= 25);
    CHECK(onMs <= 50);
  }

  SUBCASE("a switch no board serves is reported") {
    sim.Switch(99, true);
    CHECK_FALSE(sim.WaitFor(
                       [](const std::string& l) {
                         return SimValue(l, "kind") == "switchNotWired" &&
                                SimValue(l, "number") == "99";
                       },
                       1000)
                    .empty());
  }

  ppuc->Disconnect();
}

// A ROM empties its locks and the outhole with no game running, after a tilt
// or after the game.
TEST_CASE("simulator: a coil with ignoreGameOn fires without a game") {
  if (ppuc_test::SimulatorDir().empty()) {
    MESSAGE("PPUC_IO_SIM not set: board simulator tests skipped");
    return;
  }
  const auto exempt = [](std::string yaml, bool set) {
    const std::string number = "    number: 7\n";
    return yaml.replace(yaml.find(number), number.size(),
                        number + (set ? "    ignoreGameOn: true\n" : ""));
  };
  for (const bool set : {false, true}) {
    CAPTURE(set);
    TempYaml boards(exempt(GameYaml("unused"), set));
    Simulator sim(boards.path());
    TempYaml game(exempt(GameYaml(sim.Port()), set));
    auto ppuc = std::make_unique<PPUC>();
    ppuc_test::CaptureStdout([&] { ppuc->LoadConfiguration(game.path()); });
    bool connected = false;
    ppuc_test::CaptureStdout([&] { connected = ppuc->Connect(); });
    REQUIRE_MESSAGE(connected, "PPUC::Connect() against the simulator failed");
    ppuc->StartUpdates();

    const auto fires = [&](int pin, size_t mark) {
      return !sim.WaitFor(
                     [pin](const std::string& l) {
                       return IsPin(l, 1, pin) && SimValue(l, "value") != "0";
                     },
                     500, mark)
                  .empty();
    };
    const auto pulse = [&] {
      const size_t mark = sim.Mark();
      ppuc->SetSolenoidState(7, 1);
      const bool fired = fires(19, mark);
      ppuc->SetSolenoidState(7, 0);
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
      return fired;
    };

    sim.Switch(22, true);  // coin door closed, game-on never set
    REQUIRE(WaitForSwitch(*ppuc, 22, 1, 2000));
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    CHECK(pulse() == set);
    // The sling waits for the game.
    const size_t sling = sim.Mark();
    sim.PulseSwitch(30, 15);
    CHECK_FALSE(fires(20, sling));
    // The game ends: the same as before it.
    ppuc->SetSolenoidState(25, 1);
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    CHECK(pulse());
    ppuc->SetSolenoidState(25, 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    CHECK(pulse() == set);
    // The coin door cuts it.
    sim.Switch(22, false);
    REQUIRE(WaitForSwitch(*ppuc, 22, 0, 2000));
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    CHECK_FALSE(pulse());
    ppuc->Disconnect();
  }
}

// A Stern SAM's RGB insert and lamps above 255: a string on board 1 and a lamp
// matrix on board 2. LED 0 follows three lamps, two of them above 255; LED 1
// has lamp 300 to itself. An effect on LED 3 starts with lamp 276, and one on
// LED 4 with lamp 1, which no board has: its number is free on the bus.
std::string SamYaml(const std::string& port) {
  const auto effect = [](int segment, int lamp) {
    return "      - {segment: " + std::to_string(segment) +
           ", simpleTrigger: {source: lamp, number: " + std::to_string(lamp) +
           ", value: 1}, colors: ['FF0000'], duration: 0, effect: static, "
           "reverse: 0, speed: 1000, mode: 0, priority: 1, repeat: -1}\n";
  };
  return R"YAML(
ppucVersion: 1
rom: simtest
serialPort: )YAML" +
         port + R"YAML(
platform: SAM
debug: false
coinDoorClosedSwitch: 22
gameOnSolenoid: 33
boards:
  -
    number: 1
    type: IO_16_8_1
    pollEvents: true
  -
    number: 2
    type: Out_8x10
    pollEvents: false
switches:
  - {description: 'A', number: 11, board: 1, port: 3, debounce: 5, debounceMode: standard}
lampMatrix:
  board: 2
  rows: 10
  lamps:
    - {description: 'Matrix', port: 0, number: 310}
ledStripes:
  -
    board: 1
    port: 29
    ledType: GRB
    brightness: 255
    amount: 5
    afterGlow: 0
    lightUp: 0
    segments:
      - {number: 0, from: 3, to: 3}
      - {number: 1, from: 4, to: 4}
    effects:
)YAML" + effect(0, 276) + effect(1, 1) + R"YAML(    lamps:
      - {description: 'Warp', ledNumber: 0, red: 101, green: 276, blue: 339}
      - {description: 'Alone', ledNumber: 1, number: 300, color: FFFFFF}
      - {description: 'Matrix lamp', ledNumber: 2, number: 40, color: FFFFFF}
)YAML";
}

TEST_CASE("simulator: three lamps mix a color, and lamps above 255 light") {
  if (ppuc_test::SimulatorDir().empty()) {
    MESSAGE("PPUC_IO_SIM not set: board simulator tests skipped");
    return;
  }
  TempYaml boards(SamYaml("unused"));
  Simulator sim(boards.path());
  TempYaml game(SamYaml(sim.Port()));
  auto ppuc = std::make_unique<PPUC>();
  ppuc_test::CaptureStdout([&] { ppuc->LoadConfiguration(game.path()); });
  bool connected = false;
  ppuc_test::CaptureStdout([&] { connected = ppuc->Connect(); });
  REQUIRE_MESSAGE(connected, "PPUC::Connect() against the simulator failed");
  ppuc->StartUpdates();

  // What a LED at full brightness shows: "fe" for 255.
  const auto shows = [&](int led, const std::string& color, size_t from) {
    return !sim.WaitFor(
                   [&](const std::string& l) {
                     return SimValue(l, "ev") == "leds" &&
                            SimValue(l, std::to_string(led).c_str()) == color;
                   },
                   2000, from)
                .empty();
  };
  const auto lampChanged = [&](bool on, size_t from) {
    return !sim.WaitFor(
                   [&](const std::string& l) {
                     return SimValue(l, "ev") == "lamp" &&
                            SimValue(l, "board") == "2" &&
                            SimValue(l, "on") == (on ? "true" : "false");
                   },
                   2000, from)
                .empty();
  };

  // PinMAME's numbers are what the host sees and lists.
  std::set<int> numbers;
  for (const PPUCLamp& lamp : ppuc->GetLamps()) numbers.insert(lamp.number);
  CHECK(numbers == std::set<int>{40, 101, 276, 300, 310, 339});

  size_t mark = sim.Mark();
  ppuc->SetLampState(101, 1);
  CHECK(shows(0, "fe0000", mark));
  mark = sim.Mark();
  ppuc->SetLampState(276, 1);
  CHECK(shows(0, "fefe00", mark));
  CHECK(shows(3, "fe0000", mark));  // the effect
  mark = sim.Mark();
  ppuc->SetLampState(101, 0);
  ppuc->SetLampState(339, 1);
  CHECK(shows(0, "00fefe", mark));

  mark = sim.Mark();
  ppuc->SetLampState(300, 1);
  CHECK(shows(1, "fefefe", mark));
  mark = sim.Mark();
  REQUIRE(ppuc->SetLampColor(300, 0x00FF00));
  CHECK(shows(1, "00fe00", mark));

  mark = sim.Mark();
  ppuc->SetLampState(310, 1);
  CHECK(lampChanged(true, mark));
  mark = sim.Mark();
  ppuc->SetLampState(310, 0);
  CHECK(lampChanged(false, mark));

  // Neither lamp 40's LED nor the effect of a lamp no board has.
  for (const std::string& l : sim.Lines()) {
    if (SimValue(l, "ev") != "leds") continue;
    for (const char* led : {"2", "4"}) {
      const std::string color = SimValue(l, led);
      CHECK((color.empty() || color == "000000"));
    }
  }
  CHECK(sim.WaitFor(
               [](const std::string& l) {
                 return SimValue(l, "kind") == "configRefused";
               },
               200)
            .empty());
  ppuc->Disconnect();
}

// A Gottlieb's lamps start at 0, which the board takes for no lamp.
TEST_CASE("simulator: lamp 0 of a Gottlieb lights on a lamp matrix") {
  if (ppuc_test::SimulatorDir().empty()) {
    MESSAGE("PPUC_IO_SIM not set: board simulator tests skipped");
    return;
  }
  const auto gottlieb = [](std::string yaml) {
    yaml.replace(yaml.find("platform: SAM"), 13, "platform: GTS3");
    return yaml.replace(yaml.find("number: 310"), 11, "number: 0");
  };
  TempYaml boards(gottlieb(SamYaml("unused")));
  Simulator sim(boards.path());
  TempYaml game(gottlieb(SamYaml(sim.Port())));
  auto ppuc = std::make_unique<PPUC>();
  ppuc_test::CaptureStdout([&] { ppuc->LoadConfiguration(game.path()); });
  bool connected = false;
  ppuc_test::CaptureStdout([&] { connected = ppuc->Connect(); });
  REQUIRE_MESSAGE(connected, "PPUC::Connect() against the simulator failed");
  ppuc->StartUpdates();
  for (const bool on : {true, false}) {
    const size_t mark = sim.Mark();
    ppuc->SetLampState(0, on ? 1 : 0);
    CHECK(!sim.WaitFor(
                  [&](const std::string& l) {
                    return SimValue(l, "ev") == "lamp" &&
                           SimValue(l, "board") == "2" &&
                           SimValue(l, "on") == (on ? "true" : "false");
                  },
                  2000, mark)
               .empty());
  }
  ppuc->Disconnect();
}

// Star Trek's GI: one relay on the machine, several circuits on outputs. The
// one on GPIO 15 is a mid-power output, on while its pin is low.
std::string GiYaml(const std::string& port, int string = 1) {
  const auto output = [](const char* type, int number, int board, int pin) {
    return "  - {description: 'O', type: " + std::string(type) +
           ", number: " + std::to_string(number) +
           ", board: " + std::to_string(board) +
           ", port: " + std::to_string(pin) +
           ", power: 200, minPulseTime: 0, maxPulseTime: 100, holdPower: 0, "
           "holdPowerActivationTime: 0, fastFlipSwitch: 0}\n";
  };
  return SamYaml(port) + "pwmOutput:\n" + output("gi", string, 1, 15) +
         output("gi", string, 1, 20) + output("gi", 2, 1, 21) +
         output("gi", 1, 2, 23) + output("coil", 1, 1, 22) +
         output("lamp", 1, 1, 23);
}

TEST_CASE("an output follows a GI string that exists") {
  CHECK(ppuc_test::LoadAndCaptureError(GiYaml("unused")) == "");
  for (const int string : {0, 6}) {
    CHECK(ppuc_test::LoadAndCaptureError(GiYaml("unused", string))
              .find("GI string " + std::to_string(string)) !=
          std::string::npos);
  }
}

TEST_CASE("simulator: outputs follow their GI string") {
  if (ppuc_test::SimulatorDir().empty()) {
    MESSAGE("PPUC_IO_SIM not set: board simulator tests skipped");
    return;
  }
  TempYaml boards(GiYaml("unused"));
  Simulator sim(boards.path());
  TempYaml game(GiYaml(sim.Port()));
  auto ppuc = std::make_unique<PPUC>();
  ppuc_test::CaptureStdout([&] { ppuc->LoadConfiguration(game.path()); });
  bool connected = false;
  ppuc_test::CaptureStdout([&] { connected = ppuc->Connect(); });
  REQUIRE_MESSAGE(connected, "PPUC::Connect() against the simulator failed");

  // Neither a coil nor a lamp of the game.
  REQUIRE(ppuc->GetCoils().size() == 2);

  const auto becomes = [&](int pin, bool on, size_t from) {
    return !sim.WaitFor(
                   [&](const std::string& l) {
                     return IsPin(l, 1, pin) &&
                            (SimValue(l, "value") != "0") == on;
                   },
                   2000, from)
                .empty();
  };
  const auto matrixLamp = [&](bool on, size_t from) {
    return !sim.WaitFor(
                   [&](const std::string& l) {
                     return SimValue(l, "board") == "2" &&
                            ((SimValue(l, "ev") == "lamp" &&
                              SimValue(l, "on") == (on ? "true" : "false")) ||
                             (IsPin(l, 2, 23) &&
                              (SimValue(l, "value") != "0") == on));
                   },
                   2000, from)
                .empty();
  };

  // On from the start, without game-on: the relay's rest.
  size_t mark = sim.Mark();
  ppuc->StartUpdates();
  CHECK(becomes(15, true, mark));
  CHECK(becomes(20, true, mark));
  CHECK(matrixLamp(true, mark));
  for (const bool on : {false, true}) {
    CAPTURE(on);
    mark = sim.Mark();
    ppuc->SetGIState(1, on ? 3 : 0);
    CHECK(becomes(15, on, mark));
    CHECK(becomes(20, on, mark));
    CHECK(matrixLamp(on, mark));
  }
  // The other string, lamp 1 and coil 1 are nobody else's.
  for (const std::string& l : sim.Lines()) {
    for (const int pin : {21, 22, 23}) {
      CHECK_FALSE((IsPin(l, 1, pin) && SimValue(l, "value") != "0"));
    }
  }
  mark = sim.Mark();
  ppuc->SetGIState(2, 8);
  CHECK(becomes(21, true, mark));
  mark = sim.Mark();
  ppuc->SetLampState(1, 1);
  CHECK(becomes(23, true, mark));
  CHECK(sim.WaitFor(
               [](const std::string& l) {
                 return SimValue(l, "kind") == "configRefused";
               },
               200)
            .empty());
  ppuc->Disconnect();
}

// The same insert with mixColors: one lamp on the bus whose color libppuc
// sends. LED 0 mixes 101, 276 and 339, and lamp 276 still starts its effect.

// Needs firmware 0.5.20: before it a board kept only the last of them.
TEST_CASE("simulator: outputs that share a number switch together") {
  if (ppuc_test::SimulatorDir().empty()) {
    MESSAGE("PPUC_IO_SIM not set: board simulator tests skipped");
    return;
  }
  const auto yaml = [](const std::string& port) {
    std::string outputs = "pwmOutput:\n";
    for (const int pin : {15, 20, 21}) {
      outputs += "  - {description: 'O', type: lamp, number: 5, board: 1, "
                 "port: " +
                 std::to_string(pin) +
                 ", power: 200, minPulseTime: 0, maxPulseTime: 0, "
                 "holdPower: 0, holdPowerActivationTime: 0, "
                 "fastFlipSwitch: 0}\n";
    }
    return SamYaml(port) + outputs;
  };
  TempYaml boards(yaml("unused"));
  Simulator sim(boards.path());
  TempYaml game(yaml(sim.Port()));
  auto ppuc = std::make_unique<PPUC>();
  ppuc_test::CaptureStdout([&] { ppuc->LoadConfiguration(game.path()); });
  bool connected = false;
  ppuc_test::CaptureStdout([&] { connected = ppuc->Connect(); });
  REQUIRE_MESSAGE(connected, "PPUC::Connect() against the simulator failed");
  ppuc->StartUpdates();

  for (const bool on : {true, false}) {
    const size_t mark = sim.Mark();
    ppuc->SetLampState(5, on ? 1 : 0);
    for (const int pin : {15, 20, 21}) {
      CAPTURE(on);
      CAPTURE(pin);
      CHECK(!sim.WaitFor(
                    [&](const std::string& l) {
                      return IsPin(l, 1, pin) &&
                             (SimValue(l, "value") != "0") == on;
                    },
                    2000, mark)
                 .empty());
    }
  }
}

TEST_CASE("simulator: an insert mixes its color from three levels") {
  if (ppuc_test::SimulatorDir().empty()) {
    MESSAGE("PPUC_IO_SIM not set: board simulator tests skipped");
    return;
  }
  const auto mixed = [](std::string yaml) {
    const std::string blue = "blue: 339";
    return yaml.replace(yaml.find(blue), blue.size(),
                        blue + ", mixColors: true");
  };
  TempYaml boards(mixed(SamYaml("unused")));
  Simulator sim(boards.path());
  TempYaml game(mixed(SamYaml(sim.Port())));
  auto ppuc = std::make_unique<PPUC>();
  ppuc_test::CaptureStdout([&] { ppuc->LoadConfiguration(game.path()); });
  CHECK(ppuc->GetMixedLamps() == std::set<uint16_t>{101, 276, 339});
  bool connected = false;
  ppuc_test::CaptureStdout([&] { connected = ppuc->Connect(); });
  REQUIRE_MESSAGE(connected, "PPUC::Connect() against the simulator failed");
  // The lamp test still finds the three.
  std::set<int> numbers;
  for (const PPUCLamp& lamp : ppuc->GetLamps()) numbers.insert(lamp.number);
  CHECK(numbers == std::set<int>{40, 101, 276, 300, 310, 339});
  ppuc->StartUpdates();

  const auto led = [&](int number, const std::string& color, size_t from) {
    return !sim.WaitFor(
                   [&](const std::string& l) {
                     return SimValue(l, "ev") == "leds" &&
                            SimValue(l, std::to_string(number).c_str()) ==
                                color;
                   },
                   2000, from)
                .empty();
  };
  const auto set = [&](int r, int g, int b) {
    ppuc->BeginLamps();
    ppuc->SetLampLevel(101, r);
    ppuc->SetLampLevel(276, g);
    ppuc->SetLampLevel(339, b);
    ppuc->EndLamps();
  };

  size_t mark = sim.Mark();
  set(255, 90, 0);
  // Never white, its configured color, on the way.
  const std::string first = sim.WaitFor(
      [](const std::string& l) {
        return SimValue(l, "ev") == "leds" && !SimValue(l, "0").empty() &&
               SimValue(l, "0") != "000000";
      },
      2000, mark);
  CHECK(SimValue(first, "0") == "fe5400");
  CHECK(led(3, "fe0000", mark));  // the effect of lamp 276

  mark = sim.Mark();
  set(120, 42, 0);  // dimmer, the same color
  set(0, 0, 0);
  CHECK(led(0, "000000", mark));
  mark = sim.Mark();
  set(0, 200, 220);
  CHECK(led(0, "00fefe", mark));
  // On and off as the lamp test has it.
  set(0, 0, 0);
  mark = sim.Mark();
  ppuc->SetLampState(339, 1);
  CHECK(led(0, "0000fe", mark));
  CHECK(sim.WaitFor(
               [](const std::string& l) {
                 return SimValue(l, "kind") == "configRefused";
               },
               200)
            .empty());
  ppuc->Disconnect();
}

// IO_16_8_1's matrix timing: strobeTime and readDelay reach the board as
// config tuples under its switch matrix, and it takes them.
TEST_CASE("simulator: a matrix's strobe and read delay reach the board") {
  if (ppuc_test::SimulatorDir().empty()) {
    MESSAGE("PPUC_IO_SIM not set: board simulator tests skipped");
    return;
  }
  const std::string matrix = R"YAML(switchMatrix:
  description: 'matrix'
  board: 1
  activeLow: true
  rows: 4
  strobeTime: 400
  readDelay: 150
  switches:
    -
      description: 'matrix switch'
      board: 1
      port: 0
      number: 40
)YAML";
  // Before pwmOutput: the matrix comes first in a game's YAML too.
  auto withMatrix = [&](const std::string& yaml) {
    std::string out = yaml;
    out.insert(out.find("pwmOutput:"), matrix);
    return out;
  };
  TempYaml boards(withMatrix(GameYaml("unused")));
  Simulator sim(boards.path());
  TempYaml game(withMatrix(GameYaml(sim.Port())));
  auto ppuc = std::make_unique<PPUC>();
  ppuc_test::CaptureStdout([&] { ppuc->LoadConfiguration(game.path()); });
  bool connected = false;
  ppuc_test::CaptureStdout([&] { connected = ppuc->Connect(); });
  REQUIRE_MESSAGE(connected, "PPUC::Connect() against the simulator failed");
  auto accepted = [&](int key, int value) {
    return !sim.WaitFor(
                   [&](const std::string& l) {
                     return SimValue(l, "ev") == "config" &&
                            SimValue(l, "board") == "1" &&
                            SimValue(l, "topic") == std::to_string(120) &&
                            SimValue(l, "key") == std::to_string(key) &&
                            SimValue(l, "value") == std::to_string(value);
                   },
                   3000)
                .empty();
  };
  CHECK(accepted(CONFIG_TOPIC_STROBE_TIME, 400));
  CHECK(accepted(CONFIG_TOPIC_READ_DELAY, 150));
  CHECK(sim.WaitFor(
               [](const std::string& l) {
                 return SimValue(l, "kind") == "configRefused";
               },
               200)
            .empty());
  ppuc->Disconnect();
}

TEST_CASE("simulator: a board that is not there") {
  if (ppuc_test::SimulatorDir().empty()) {
    MESSAGE("PPUC_IO_SIM not set: board simulator tests skipped");
    return;
  }
  TempYaml boards(GameYaml("unused"));
  Simulator sim(boards.path(), "--absent 2");
  TempYaml game(GameYaml(sim.Port()));

  SUBCASE("stops the startup unless it is skipped") {
    auto ppuc = std::make_unique<PPUC>();
    ppuc_test::CaptureStdout([&] { ppuc->LoadConfiguration(game.path()); });
    bool connected = true;
    ppuc_test::CaptureStdout([&] { connected = ppuc->Connect(); });
    CHECK_FALSE(connected);
    ppuc->Disconnect();
  }

  SUBCASE("becomes virtual when skipped, as on a bench (--skip-boards)") {
    auto ppuc = std::make_unique<PPUC>();
    ppuc_test::CaptureStdout([&] { ppuc->LoadConfiguration(game.path()); });
    ppuc->SetSkippedBoardsCsv("2");
    bool connected = false;
    ppuc_test::CaptureStdout([&] { connected = ppuc->Connect(); });
    REQUIRE(connected);
    CHECK_FALSE(ppuc->IsBoardVirtualized(1));
    CHECK(ppuc->IsBoardVirtualized(2));
    ppuc->StartUpdates();
    // The host answers for the missing board; the present one still reports.
    sim.Switch(11, true);
    CHECK(WaitForSwitch(*ppuc, 11, 1, 3000));
    ppuc->Disconnect();
  }
}

TEST_CASE("simulator: a declared virtual board needs no hardware") {
  if (ppuc_test::SimulatorDir().empty()) {
    MESSAGE("PPUC_IO_SIM not set: board simulator tests skipped");
    return;
  }
  // A ROM-less game's host-owned board (its tilt inhibit switch): nothing on
  // the bus answers for it, and the simulator does not start one.
  std::string yaml = GameYaml("unused");
  const std::string board2 =
      "    number: 2\n    type: Opto_16\n    pollEvents: true\n";
  REQUIRE(yaml.find(board2) != std::string::npos);
  yaml.replace(
      yaml.find(board2), board2.size(),
      board2 +
          "  -\n    number: 3\n    pollEvents: false\n    virtual: true\n");
  // Its switch, which the host asserts: no frame for it may go out either.
  const std::string switches = "switches:\n";
  yaml.replace(
      yaml.find(switches), switches.size(),
      switches +
          "  -\n    description: 'TILT INHIBIT'\n    number: 40\n    board: 3\n"
          "    port: 3\n    debounce: 5\n    debounceMode: standard\n");
  TempYaml boards(yaml);
  Simulator sim(boards.path());
  std::string game = yaml;
  game.replace(game.find("serialPort: unused"),
               std::string("serialPort: unused").size(),
               "serialPort: " + sim.Port());
  TempYaml gameYaml(game);
  auto ppuc = std::make_unique<PPUC>();
  ppuc_test::CaptureStdout([&] { ppuc->LoadConfiguration(gameYaml.path()); });
  bool connected = false;
  ppuc_test::CaptureStdout([&] { connected = ppuc->Connect(); });
  REQUIRE(connected);
  CHECK(ppuc->IsBoardVirtualized(3));
  CHECK_FALSE(ppuc->IsBoardVirtualized(1));
  // The admin queries ask the boards on the bus only: the host-owned one is
  // not reported as a board that did not answer.
  for (const PPUCBoardDiagnostics& d : ppuc->QueryBoardDiagnostics()) {
    CHECK(d.board != 3);
    CHECK(d.responded);
  }
  for (const PPUCBoardStats& s : ppuc->QueryBoardStats()) {
    CHECK(s.board != 3);
  }
  for (const PPUCBoardVersion& v : ppuc->QueryBoardVersions(500)) {
    CHECK(v.board != 3);
  }
  ppuc->Disconnect();
}

TEST_CASE("simulator: the bus without a game") {
  if (ppuc_test::SimulatorDir().empty()) {
    MESSAGE("PPUC_IO_SIM not set: board simulator tests skipped");
    return;
  }
  // Boards 1 and 2 of the game, board 2 left out: a scan must find 1 alone,
  // and no configuration is loaded on the host.
  TempYaml boards(GameYaml("unused"));
  Simulator sim(boards.path(), "--absent 2");
  auto host = std::make_unique<PPUC>();
  host->SetSerial(sim.Port().c_str());
  REQUIRE(host->OpenBus());

  SUBCASE("a scan finds the boards that answer") {
    const std::vector<PPUCBoardVersion> found = host->ScanBoards();
    REQUIRE(found.size() == ppuc::v2::kMaxBoards);
    for (const PPUCBoardVersion& v : found) {
      CHECK(v.responded == (v.board == 1));
    }
    CHECK(found[1].boardType == ppuc::v2::kBoardTypeIo16_8_1);
    CHECK(found[1].FirmwareOrdinal() > 0);
    const PPUCBoardStats stats = host->QueryBoardStatsAt(1);
    CHECK(stats.responded);
    CHECK_FALSE(host->QueryBoardStatsAt(2, 50).responded);
    CHECK(host->QueryBoardDiagnosticsAt(1).responded);
  }

  SUBCASE("a firmware transfer reboots the board into the new image") {
    std::vector<uint8_t> image(4096);
    for (size_t i = 0; i < image.size(); ++i) {
      image[i] = static_cast<uint8_t>(i * 7);
    }
    size_t lastSent = 0;
    const PPUCFirmwareUpdateResult result = host->UpdateBoardFirmware(
        1, ppuc::v2::kBoardTypeIo16_8_1, image.data(), image.size(),
        [](uint8_t, size_t sent, size_t, void* user) {
          *static_cast<size_t*>(user) = sent;
        },
        &lastSent);
    CHECK_MESSAGE(result.ok, result.error);
    CHECK(lastSent == image.size());
    // Back after its reboot, saying why it started. The board keeps
    // answering for the 3 s it gives its LEDs to go dark
    // (WAIT_FOR_EFFECT_CONTROLLER_RESET) before it restarts.
    uint8_t cause = 0;
    for (int i = 0; i < 50 && cause != ppuc::v2::kResetCauseFirmwareUpdate;
         ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
      const PPUCBoardStats stats = host->QueryBoardStatsAt(1, 100);
      cause = stats.responded ? stats.resetCause : 0;
    }
    CHECK(cause == ppuc::v2::kResetCauseFirmwareUpdate);
    CHECK(host->QueryBoardVersionAt(1).responded);
  }

  SUBCASE("an image for another board type is refused before a byte") {
    std::vector<uint8_t> image(512, 0xAA);
    const PPUCFirmwareUpdateResult result = host->UpdateBoardFirmware(
        1, ppuc::v2::kBoardTypeOpto16, image.data(), image.size());
    CHECK_FALSE(result.ok);
    CHECK(result.bytesSent == 0);
  }

  host->CloseBus();
}

#endif

namespace {

// What the wire carried between two marks: the host's output frames a second,
// the quiet time after each chain (from the end of a board's frame to the
// host's next frame), and the collisions.
struct Cadence {
  size_t outputFrames = 0;
  double framesPerSec = 0;
  double minQuietUs = 1e9;
  double medianQuietUs = 0;
  int collisions = 0;
};

Cadence MeasureCadence(Simulator& sim, int ms) {
  const size_t mark = sim.Mark();
  std::this_thread::sleep_for(std::chrono::milliseconds(ms));
  const auto lines = sim.Lines();
  Cadence c;
  double firstStart = -1, lastStart = -1, previousEnd = -1;
  bool previousFromBoard = false;
  std::vector<double> quiet;
  for (size_t i = mark; i < lines.size(); i++) {
    const std::string& l = lines[i];
    if (SimValue(l, "ev") != "frame") continue;
    const std::string type = SimValue(l, "type");
    if (type == "collision" || SimValue(l, "collision") == "true") {
      c.collisions++;
    }
    const double start = std::atof(SimValue(l, "start").c_str());
    const double end = start + std::atof(SimValue(l, "us").c_str()) / 1e6;
    const bool fromBoard = !SimValue(l, "board").empty();
    if (type == "output" && !fromBoard) {
      if (firstStart < 0) firstStart = start;
      lastStart = start;
      c.outputFrames++;
    }
    if (!fromBoard && previousFromBoard) {
      quiet.push_back((start - previousEnd) * 1e6);
    }
    previousEnd = end;
    previousFromBoard = fromBoard;
  }
  if (c.outputFrames > 1) {
    c.framesPerSec = (c.outputFrames - 1) / (lastStart - firstStart);
  }
  if (!quiet.empty()) {
    std::sort(quiet.begin(), quiet.end());
    c.minQuietUs = quiet.front();
    c.medianQuietUs = quiet[quiet.size() / 2];
  }
  return c;
}

}  // namespace

// Runtime.OutputFrameFixedRate: off, the interval is the quiet time after the
// chain; on, a frame every interval with the chain inside it, and at least
// the minimum gap after the chain. Five boards, as on Dirty Harry, where it
// makes the difference between ~130 and ~250 frames a second.
TEST_CASE(
    "simulator: output frame pacing after the chain and at a fixed rate") {
  if (ppuc_test::SimulatorDir().empty()) {
    MESSAGE("PPUC_IO_SIM not set: board simulator tests skipped");
    return;
  }
  std::string yaml = GameYaml("unused");
  const std::string board2 =
      "    number: 2\n    type: Opto_16\n    pollEvents: true\n";
  REQUIRE(yaml.find(board2) != std::string::npos);
  yaml.replace(
      yaml.find(board2), board2.size(),
      board2 +
          "  -\n    number: 3\n    type: IO_16_8_1\n    pollEvents: true\n"
          "  -\n    number: 4\n    type: IO_16_8_1\n    pollEvents: true\n"
          "  -\n    number: 5\n    type: IO_16_8_1\n    pollEvents: true\n");
  TempYaml boards(yaml);
  Simulator sim(boards.path());
  std::string game = yaml;
  game.replace(game.find("serialPort: unused"),
               std::string("serialPort: unused").size(),
               "serialPort: " + sim.Port());
  TempYaml gameYaml(game);
  auto ppuc = std::make_unique<PPUC>();
  ppuc_test::CaptureStdout([&] { ppuc->LoadConfiguration(gameYaml.path()); });
  ppuc->SetOutputFrameIntervalMs(4);
  bool connected = false;
  ppuc_test::CaptureStdout([&] { connected = ppuc->Connect(); });
  REQUIRE(connected);
  ppuc->StartUpdates();
  sim.Send("{\"cmd\":\"frames\",\"on\":true}");
  // Past the startup poll hold.
  std::this_thread::sleep_for(std::chrono::milliseconds(500));

  const Cadence after = MeasureCadence(sim, 2000);
  MESSAGE("after the chain: " << after.framesPerSec << " frames/s, quiet "
                              << after.minQuietUs << " us min, "
                              << after.medianQuietUs << " us median");
  REQUIRE(after.outputFrames > 50);
  // The whole interval after a chain of five boards: well short of 250.
  CHECK(after.framesPerSec < 175);
  CHECK(after.medianQuietUs >= 3800);
  CHECK(after.collisions == 0);

  ppuc->SetOutputFrameMinGapUs(500);
  ppuc->SetOutputFrameFixedRate(true);
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  const Cadence fixed = MeasureCadence(sim, 2000);
  MESSAGE("fixed rate: " << fixed.framesPerSec << " frames/s, quiet "
                         << fixed.minQuietUs << " us min, "
                         << fixed.medianQuietUs << " us median");
  REQUIRE(fixed.outputFrames > 50);
  // Never faster than the interval. How close it comes to 250 depends on how
  // fast the simulated boards answer, which a loaded machine slows (each
  // board is a process): on a quiet Mac this is ~240, with the chain inside
  // the interval. What holds on any machine: the quiet time after the chain
  // is the gap plus what is left of the interval, not the whole interval.
  CHECK(fixed.framesPerSec < 255);
  CHECK(fixed.medianQuietUs < 2500);
  // The host sees the chain end when its last byte has arrived, then waits
  // the gap; a little tolerance for when the simulator stamps the frame.
  CHECK(fixed.minQuietUs >= 450);
  CHECK(fixed.collisions == 0);

  ppuc->Disconnect();
}

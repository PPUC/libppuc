// The LED strings on the PPUC/CPU (`cpuLedStripes`): the configuration, the
// scheduler, its callback, and the same effects on a simulated IO board next
// to it. See src/CpuLeds.h for the rules both follow.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "ConfigFixture.h"
#include "CpuLeds.h"
#include "SimulatorFixture.h"
#include "io-boards/Event.h"

using ppuc::LedEffectScheduler;

namespace {

constexpr uint8_t kEffect = EVENT_SOURCE_EFFECT;
constexpr uint8_t kSwitch = EVENT_SOURCE_SWITCH;
constexpr uint8_t kLamp = EVENT_SOURCE_LIGHT;

// One effect on segment 0 of channel 0, recognised by its mode.
LedEffectScheduler::Effect Fx(uint8_t mode, int priority, int repeat,
                              uint32_t durationMs, uint8_t segment = 0) {
  LedEffectScheduler::Effect e;
  e.shown.mode = mode;
  e.shown.segment = segment;
  e.shown.colors[0] = 0xFF0000;
  e.priority = priority;
  e.repeat = repeat;
  e.durationMs = durationMs;
  return e;
}

void Add(LedEffectScheduler& s, const LedEffectScheduler::Effect& e,
         uint16_t number, uint8_t source = kEffect, uint8_t value = 1) {
  s.AddTrigger(s.AddEffect(e), source, number, value);
}

// The changes as "segment:mode", "segment:-" for dark.
std::string Changes(LedEffectScheduler& s) {
  std::string out;
  for (const PPUCCpuLedEffect& c : s.TakeChanges()) {
    if (!out.empty()) out += " ";
    out += std::to_string(c.segment) + ":" +
           (c.colors[0] ? std::to_string(c.mode) : "-");
  }
  return out;
}

std::string At(LedEffectScheduler& s, uint32_t now) {
  s.Update(now);
  return Changes(s);
}

std::string On(LedEffectScheduler& s, uint16_t number, uint32_t now,
               uint8_t source = kEffect, uint8_t value = 1) {
  s.HandleEvent(source, number, value, now);
  return Changes(s);
}

}  // namespace

TEST_CASE("cpu leds: an effect runs for its duration, then the segment is dark") {
  LedEffectScheduler s;
  Add(s, Fx(5, 1, 0, 100), 1);
  CHECK(On(s, 2, 0) == "");
  CHECK(On(s, 1, 0, kSwitch) == "");
  CHECK(On(s, 1, 0, kEffect, 2) == "");
  CHECK(On(s, 1, 1000) == "0:5");
  CHECK(s.NextUpdateIn(1000) == 101u);
  CHECK(At(s, 1100) == "");
  CHECK(At(s, 1101) == "0:-");
  CHECK_FALSE(s.NextUpdateIn(1101).has_value());
}

TEST_CASE("cpu leds: repeat counts the further times") {
  LedEffectScheduler s;
  Add(s, Fx(5, 1, 2, 100), 1);
  CHECK(On(s, 1, 0) == "0:5");
  CHECK(At(s, 101) == "0:5");
  CHECK(At(s, 202) == "0:5");
  CHECK(At(s, 303) == "0:-");
}

TEST_CASE("cpu leds: the clock may wrap") {
  LedEffectScheduler s;
  Add(s, Fx(5, 1, 0, 100), 1);
  CHECK(On(s, 1, 0xFFFFFFF0u) == "0:5");
  CHECK(At(s, 50) == "");
  CHECK(At(s, 90) == "0:-");
}

TEST_CASE("cpu leds: only a higher priority replaces an effect") {
  LedEffectScheduler s;
  Add(s, Fx(5, 2, -1, 0), 1);
  Add(s, Fx(6, 2, 0, 100), 2);
  Add(s, Fx(7, 3, 0, 100), 3);
  Add(s, Fx(8, 1, 0, 100, 1), 2);
  CHECK(On(s, 1, 0) == "0:5");
  CHECK(On(s, 1, 10) == "");     // running already: not started again
  CHECK(On(s, 2, 20) == "1:8");  // the other segment does not care
  CHECK(On(s, 3, 30) == "0:7");
  // Replaced with repeat -1: it does not come back.
  CHECK(At(s, 131) == "0:- 1:-");
}

TEST_CASE("cpu leds: repeat -2 comes back, the highest priority first") {
  LedEffectScheduler s;
  Add(s, Fx(5, 1, -2, 0), 1);
  Add(s, Fx(6, 2, -2, 0), 2);
  Add(s, Fx(7, 9, 0, 100), 3);
  CHECK(On(s, 1, 0) == "0:5");
  CHECK(On(s, 2, 0) == "0:6");
  CHECK(On(s, 3, 0) == "0:7");
  // Straight on, without a dark moment in between.
  CHECK(At(s, 101) == "0:6");
  CHECK(On(s, 3, 200) == "0:7");
  CHECK(At(s, 301) == "0:6");
}

TEST_CASE("cpu leds: an event after an effect's end finds it over") {
  LedEffectScheduler s;
  Add(s, Fx(5, 9, 0, 100), 1);
  Add(s, Fx(6, 1, 0, 100), 2);
  CHECK(On(s, 1, 0) == "0:5");
  CHECK(On(s, 2, 500) == "0:6");
}

TEST_CASE("cpu leds: a lamp triggers when it changes") {
  LedEffectScheduler s;
  Add(s, Fx(5, 1, 0, 100), 40, kLamp, 1);
  Add(s, Fx(6, 1, 0, 100), 40, kLamp, 0);
  CHECK(s.TriggerLamps() == std::set<uint16_t>{40});
  CHECK(On(s, 40, 0, kLamp, 0) == "");  // off from the beginning
  CHECK(On(s, 40, 0, kLamp, 1) == "0:5");
  CHECK(At(s, 101) == "0:-");
  CHECK(On(s, 40, 200, kLamp, 1) == "");
  CHECK(On(s, 40, 300, kLamp, 0) == "0:6");
}

TEST_CASE("cpu leds: a mode nothing sets, and any mode") {
  LedEffectScheduler s;
  auto never = Fx(5, 1, 0, 0);
  never.mode = 1;
  auto always = Fx(6, 1, 0, 0, 1);
  always.mode = -1;
  Add(s, never, 1);
  Add(s, always, 1);
  CHECK(On(s, 1, 0) == "1:6");
}

TEST_CASE("cpu leds: a reset turns everything off and forgets") {
  LedEffectScheduler s;
  Add(s, Fx(5, 1, -2, 0), 1);
  Add(s, Fx(6, 2, -1, 0), 40, kLamp);
  CHECK(On(s, 1, 0) == "0:5");
  CHECK(On(s, 40, 0, kLamp) == "0:6");
  s.Reset();
  CHECK(Changes(s) == "0:-");
  CHECK(At(s, 100) == "");
  CHECK(On(s, 40, 200, kLamp) == "0:6");
}

// --- configuration ---------------------------------------------------------

namespace {

std::string Strip(const std::string& more, const std::string& port = "21",
                  const std::string& amount = "20") {
  return "cpuLedStripes:\n  -\n    port: " + port +
         "\n    ledType: GRB\n    brightness: 50\n    amount: " + amount +
         "\n" + more;
}

const char* const kSegments =
    "    segments:\n"
    "      - {number: 3, from: 0, to: 9}\n"
    "      - {number: 1, from: 10, to: 19}\n";

std::string EffectYaml(const std::string& changed = "",
                       const std::string& to = "") {
  std::string yaml =
      "    effects:\n"
      "      - {name: Go, segment: 1, colors: ['FF0000', '00FF00'], "
      "duration: 0, effect: comet, reverse: 1, speed: 1000, mode: 0, "
      "priority: 1, repeat: -1}\n";
  if (!changed.empty()) {
    REQUIRE(yaml.find(changed) != std::string::npos);
    yaml.replace(yaml.find(changed), changed.size(), to);
  }
  return yaml;
}

std::string ErrorOf(const std::string& strips) {
  return ppuc_test::LoadAndCaptureError(ppuc_test::ValidConfig() + strips);
}

bool Contains(const std::string& text, const std::string& part) {
  return text.find(part) != std::string::npos;
}

// Collects what the callback reports.
class Receiver {
 public:
  void Take(const PPUCCpuLedEffect& e) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_effects.push_back(e);
    m_cv.notify_all();
  }
  std::vector<PPUCCpuLedEffect> WaitForCount(size_t count,
                                             int timeoutMs = 2000) {
    std::unique_lock<std::mutex> lock(m_mutex);
    m_cv.wait_for(lock, std::chrono::milliseconds(timeoutMs),
                  [&] { return m_effects.size() >= count; });
    return m_effects;
  }

 private:
  std::mutex m_mutex;
  std::condition_variable m_cv;
  std::vector<PPUCCpuLedEffect> m_effects;
};

}  // namespace

TEST_CASE("cpuLedStripes: what the host is told about the strings") {
  ppuc_test::TempYaml file(ppuc_test::ValidConfig() +
                           Strip(std::string(kSegments) + EffectYaml()) +
                           "  -\n    port: 24\n    ledType: RGBW\n"
                           "    brightness: 255\n    amount: 144\n");
  PPUC ppuc;
  CHECK(ppuc.GetCpuLedStrips().empty());
  ppuc.LoadConfiguration(file.path());
  const auto& strips = ppuc.GetCpuLedStrips();
  REQUIRE(strips.size() == 2);
  CHECK(strips[0].channel == 0);
  CHECK(strips[0].ledType == 0x52);  // NEO_GRB
  CHECK(strips[0].brightness == 50);
  CHECK(strips[0].amount == 20);
  REQUIRE(strips[0].segments.size() == 2);
  CHECK(strips[0].segments[1].from == 10);
  CHECK(strips[0].segments[1].to == 19);
  // Without segments: one over the whole string.
  CHECK(strips[1].channel == 3);
  REQUIRE(strips[1].segments.size() == 1);
  CHECK(strips[1].segments[0].from == 0);
  CHECK(strips[1].segments[0].to == 143);
}

TEST_CASE("cpuLedStripes: the callback gets the effect as configured") {
  ppuc_test::TempYaml file(ppuc_test::ValidConfig() +
                           Strip(std::string(kSegments) + EffectYaml()));
  Receiver receiver;
  PPUC ppuc;
  ppuc.LoadConfiguration(file.path());

  auto check = [](const PPUCCpuLedEffect& e) {
    CHECK(e.channel == 0);
    CHECK(e.segment == 1);  // the second of the list, its number is 1 too
    CHECK(e.mode == 44);
    CHECK(e.speed == 1000);
    CHECK(e.options == 0x80);
    CHECK(e.colors[0] == 0xFF0000);
    CHECK(e.colors[1] == 0x00FF00);
    CHECK(e.colors[2] == 0);
  };
  const auto take = [&](const PPUCCpuLedEffect& e) { receiver.Take(e); };

  SUBCASE("while it is set") {
    ppuc.SetCpuLedEffectCallback(take);
    ppuc.TriggerEvent(EVENT_SOURCE_EFFECT, HashNamedTriggerId("Go"), 1);
    const auto effects = receiver.WaitForCount(1);
    REQUIRE(effects.size() == 1);
    check(effects[0]);
  }

  SUBCASE("when it is set later") {
    ppuc.TriggerEvent(EVENT_SOURCE_EFFECT, HashNamedTriggerId("Go"), 1);
    ppuc.SetCpuLedEffectCallback(take);
    const auto effects = receiver.WaitForCount(1);
    REQUIRE(effects.size() == 1);
    check(effects[0]);
  }

  SUBCASE("not after it was taken away") {
    ppuc.SetCpuLedEffectCallback(take);
    ppuc.SetCpuLedEffectCallback(nullptr);
    ppuc.TriggerEvent(EVENT_SOURCE_EFFECT, HashNamedTriggerId("Go"), 1);
    CHECK(receiver.WaitForCount(1, 50).empty());
  }
}

TEST_CASE("cpuLedStripes: the segment is its place in the list") {
  ppuc_test::TempYaml file(
      ppuc_test::ValidConfig() +
      Strip(std::string(kSegments) + EffectYaml("segment: 1", "segment: 3")));
  Receiver receiver;
  PPUC ppuc;
  ppuc.LoadConfiguration(file.path());
  ppuc.SetCpuLedEffectCallback(
      [&](const PPUCCpuLedEffect& e) { receiver.Take(e); });
  ppuc.TriggerEvent(EVENT_SOURCE_EFFECT, HashNamedTriggerId("Go"), 1);
  const auto effects = receiver.WaitForCount(1);
  REQUIRE(effects.size() == 1);
  CHECK(effects[0].segment == 0);
}

TEST_CASE("cpuLedStripes: a slow callback does not hold up the game") {
  ppuc_test::TempYaml file(
      ppuc_test::ValidConfig() +
      Strip(std::string(kSegments) +
            EffectYaml("name: Go",
                       "simpleTrigger: {source: lamp, number: 40, value: 1}")));
  std::atomic<bool> release{false};
  std::atomic<int> calls{0};
  PPUC ppuc;
  ppuc.LoadConfiguration(file.path());
  ppuc.SetCpuLedEffectCallback([&](const PPUCCpuLedEffect&) {
    ++calls;
    while (!release) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  });
  ppuc.SetLampState(40, 1);
  for (int i = 0; i < 2000 && calls == 0; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  CHECK(calls == 1);
  // Would never return if it waited for the callback.
  for (int i = 0; i < 100; ++i) ppuc.SetLampState(40, i & 1);
  release = true;
}

TEST_CASE("cpuLedStripes: a lamp used only there is not unmapped") {
  ppuc_test::TempYaml file(
      ppuc_test::ValidConfig() +
      Strip(std::string(kSegments) +
            EffectYaml("name: Go",
                       "simpleTrigger: {source: lamp, number: 40, value: 1}")));
  PPUC ppuc;
  ppuc.LoadConfiguration(file.path());
  ppuc_test::CaptureStdout([&] {
    ppuc.SetLampState(40, 1);
    ppuc.SetLampState(41, 1);
  });
  std::string all;
  for (const std::string& line : ppuc.GetRecentAnomalies()) all += line + "\n";
  CHECK_FALSE(Contains(all, "lamp 40"));
  CHECK(Contains(all, "lamp 41"));
}

TEST_CASE("cpuLedStripes: configuration errors") {
  const std::string segments = kSegments;
  CHECK(ErrorOf(Strip(segments + EffectYaml())) == "");
  CHECK(ErrorOf(Strip("    afterGlow: 0\n    lightUp: 0\n    lamps: []\n")) ==
        "");

  for (const char* field : {"lamps", "flashers", "gi"}) {
    const std::string error =
        ErrorOf(Strip(std::string("    ") + field +
                      ":\n      - {description: x, number: 1, ledNumber: 0, "
                      "color: 'FF0000'}\n"));
    CHECK(Contains(error, "root.cpuLedStripes[0]"));
    CHECK(Contains(error, std::string("'") + field + "'"));
    CHECK(Contains(error, "only plays effects"));
  }
  CHECK(Contains(ErrorOf(Strip("    board: 1\n")), "must not name a 'board'"));
  CHECK(Contains(ErrorOf(Strip("", "20")), "port 20 is not a LED port"));
  CHECK(Contains(ErrorOf(Strip("", "25")), "port 25 is not a LED port"));
  CHECK(Contains(ErrorOf(Strip("") + Strip("").substr(15)),
                 "port 21 already has another string"));
  CHECK(Contains(ErrorOf(Strip("", "21", "0")), "amount must be"));
  CHECK(Contains(ErrorOf(Strip("", "21", "65536")), "amount must be"));
  CHECK(Contains(ErrorOf(Strip(segments, "21", "19")),
                 "segment 1 goes to LED 19, the last one is 18"));
  CHECK(Contains(ErrorOf(Strip("    segments:\n"
                               "      - {number: 0, from: 5, to: 4}\n")),
                 "segment 0 ends before it begins"));
  CHECK(Contains(ErrorOf(Strip("    segments:\n"
                               "      - {number: 0, from: 0, to: 4}\n"
                               "      - {number: 0, from: 5, to: 9}\n")),
                 "segment 0 twice"));
  std::string eleven = "    segments:\n";
  for (int i = 0; i < 11; ++i) {
    eleven += "      - {number: " + std::to_string(i) + ", from: 0, to: 1}\n";
  }
  CHECK(Contains(ErrorOf(Strip(eleven)), "more than 10 segments"));

  auto effect = [&](const std::string& from, const std::string& to) {
    return ErrorOf(Strip(segments + EffectYaml(from, to)));
  };
  CHECK(Contains(effect("segment: 1", "segment: 2"), "is for segment 2"));
  CHECK(Contains(effect("effect: comet", "effect: nonsense"), "nonsense"));
  CHECK(Contains(effect("effect: comet", "effect: 256"), "WS2812FX mode"));
  CHECK(Contains(effect("speed: 1000", "speed: 65536"), "speed must be"));
  CHECK(Contains(effect("repeat: -1", "repeat: -3"), "repeat must be"));
  CHECK(Contains(effect("priority: 1, ", ""), "priority"));
  // Without segments there is one, number 0.
  CHECK(ErrorOf(Strip(EffectYaml("segment: 1", "segment: 0"))) == "");
  CHECK(Contains(ErrorOf(Strip(EffectYaml())), "is for segment 1"));
}

// --- side by side with an IO board -----------------------------------------

#ifndef _WIN32

namespace {

using Clock = std::chrono::steady_clock;

// The same segments and effects for both. Every effect is a static color of
// its own, so the color of a segment says which one runs.
const char* const kSharedEffects = R"YAML(
    segments:
      - {number: 0, from: 0, to: 3}
      - {number: 1, from: 4, to: 7}
      - {number: 2, from: 8, to: 11}
    effects:
      # background that comes back, and what covers it
      - {segment: 0, name: Attract, colors: ['110000'], duration: 0, effect: static, reverse: 0, speed: 1000, mode: 0, priority: 1, repeat: -2}
      - {segment: 0, name: Second, colors: ['001100'], duration: 0, effect: static, reverse: 0, speed: 1000, mode: 0, priority: 2, repeat: -2}
      - {segment: 0, name: Jackpot, colors: ['000022'], duration: 300, effect: static, reverse: 0, speed: 1000, mode: 0, priority: 5, repeat: 1}
      - {segment: 0, name: Equal, colors: ['002200'], duration: 300, effect: static, reverse: 0, speed: 1000, mode: 0, priority: 2, repeat: 0}
      - {segment: 0, simpleTrigger: {source: switch, number: 11, value: 1}, colors: ['220000'], duration: 300, effect: static, reverse: 0, speed: 1000, mode: 0, priority: 3, repeat: 0}
      # a lamp's both edges, and one that is not remembered (-1)
      - {segment: 1, simpleTrigger: {source: lamp, number: 40, value: 1}, colors: ['330000'], duration: 0, effect: static, reverse: 0, speed: 1000, mode: 0, priority: 1, repeat: -1}
      - {segment: 1, simpleTrigger: {source: lamp, number: 40, value: 0}, colors: ['003300'], duration: 300, effect: static, reverse: 0, speed: 1000, mode: 0, priority: 2, repeat: 0}
      - {segment: 1, name: Jackpot, colors: ['000033'], duration: 200, effect: static, reverse: 0, speed: 1000, mode: 0, priority: 3, repeat: -2}
      # a name and a switch, both edges, a mode nobody sets, a value
      - {segment: 2, name: Both, simpleTrigger: {source: switch, number: 30, value: 1}, colors: ['440000'], duration: 300, effect: static, reverse: 0, speed: 1000, mode: 0, priority: 1, repeat: 0}
      - {segment: 2, name: Attract, colors: ['004400'], duration: 0, effect: static, reverse: 0, speed: 1000, mode: 1, priority: 9, repeat: -1}
      - {segment: 2, name: Value, value: 2, colors: ['000044'], duration: 300, effect: static, reverse: 0, speed: 1000, mode: 0, priority: 1, repeat: 2}
      - {segment: 2, simpleTrigger: {source: switch, number: 30, value: 0}, colors: ['440044'], duration: 0, effect: static, reverse: 0, speed: 1000, mode: 0, priority: 0, repeat: -1}
)YAML";

// Only for the PPUC/CPU: a switch of board 2. On board 1 it starts nothing in
// io-boards 0.5.13, though it should: the event from the other board's frame is
// marked localFast, and core 1, which runs the effects, skips those.
const char* const kOtherBoard = R"YAML(      - {segment: 2, simpleTrigger: {source: switch, number: 31, value: 1}, colors: ['550000'], duration: 200, effect: static, reverse: 0, speed: 1000, mode: 0, priority: 9, repeat: 0}
)YAML";

std::string SideBySideYaml(const std::string& port) {
  return R"YAML(
ppucVersion: 1
rom: simtest
serialPort: )YAML" +
         port + R"YAML(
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
  - {description: 'A', number: 11, board: 1, port: 3, debounce: 5, debounceMode: standard}
  - {description: 'B', number: 30, board: 1, port: 4, debounce: 5, debounceMode: standard}
  - {description: 'C', number: 31, board: 2, port: 4, debounce: 5, debounceMode: standard}
ledStripes:
  -
    board: 1
    port: 29
    ledType: GRB
    brightness: 255
    amount: 13
    afterGlow: 0
    lightUp: 0
    lamps:
      - {description: 'the board has to know lamp 40', number: 40, ledNumber: 12, color: 'FFFFFF'}
)YAML" + (kSharedEffects + 1) +
         R"YAML(cpuLedStripes:
  -
    port: 21
    ledType: GRB
    brightness: 255
    amount: 12
)YAML" + (kSharedEffects + 1) +
         kOtherBoard;
}

// What brightness 255 leaves of a color on an IO board's string: WS2812FX
// scales with c * 255 / 256.
std::string AsShown(uint32_t color) {
  uint32_t shown = 0;
  for (int shift = 0; shift < 32; shift += 8) {
    shown |= ((((color >> shift) & 0xFF) * 255) >> 8) << shift;
  }
  char text[16];
  snprintf(text, sizeof(text), "%06x", static_cast<unsigned>(shown));
  return text;
}

struct Seen {
  std::string color;
  int ms;
};

std::string Text(const std::vector<Seen>& seen) {
  std::string out;
  for (const Seen& s : seen) {
    out += s.color + " at " + std::to_string(s.ms) + " ms\n";
  }
  return out;
}

void Note(std::vector<Seen>& seen, const std::string& color, int ms) {
  // The color is all there is to see: a repeat looks like going on.
  if (seen.empty() ? color == "000000" : seen.back().color == color) return;
  seen.push_back({color, ms});
}

// Between two effects a board's segment is dark for a frame, which the
// simulator reports or not. LedEffectScheduler leaves that moment out.
std::vector<Seen> WithoutBlinks(const std::vector<Seen>& seen) {
  std::vector<Seen> out;
  for (size_t i = 0; i < seen.size(); ++i) {
    const bool blink = seen[i].color == "000000" && i + 1 < seen.size() &&
                       seen[i + 1].ms - seen[i].ms < 80;
    if (!blink) Note(out, seen[i].color, seen[i].ms);
  }
  return out;
}

}  // namespace

TEST_CASE("simulator: the PPUC/CPU starts the effects an IO board starts") {
  if (ppuc_test::SimulatorDir().empty()) {
    MESSAGE("PPUC_IO_SIM not set: board simulator tests skipped");
    return;
  }
  ppuc_test::TempYaml boards(SideBySideYaml("unused"));
  ppuc_test::Simulator sim(boards.path());
  ppuc_test::TempYaml game(SideBySideYaml(sim.Port()));

  std::mutex mutex;
  std::map<int, std::vector<std::pair<Clock::time_point, std::string>>> cpuRaw;
  auto ppuc = std::make_unique<PPUC>();
  ppuc_test::CaptureStdout([&] { ppuc->LoadConfiguration(game.path()); });
  ppuc->SetCpuLedEffectCallback([&](const PPUCCpuLedEffect& e) {
    std::lock_guard<std::mutex> lock(mutex);
    cpuRaw[e.segment].push_back({Clock::now(), AsShown(e.colors[0])});
  });
  bool connected = false;
  const std::string log =
      ppuc_test::CaptureStdout([&] { connected = ppuc->Connect(); });
  REQUIRE_MESSAGE(connected, log);
  ppuc->StartUpdates();
  std::this_thread::sleep_for(std::chrono::milliseconds(500));

  // What the simulated string shows, with the time its lines arrive.
  std::map<int, std::vector<Seen>> board;
  std::map<int, std::vector<Seen>> cpu;
  size_t next = sim.Mark();
  const auto start = Clock::now();
  auto run = [&](int ms) {
    const auto end = Clock::now() + std::chrono::milliseconds(ms);
    while (Clock::now() < end) {
      const size_t mark = sim.Mark();
      if (mark > next) {
        const std::vector<std::string> lines = sim.Lines();
        const int at = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                Clock::now() - start)
                .count());
        for (; next < mark; ++next) {
          if (ppuc_test::SimValue(lines[next], "ev") != "leds") continue;
          for (int segment = 0; segment < 3; ++segment) {
            const std::string color = ppuc_test::SimValue(
                lines[next], std::to_string(segment * 4).c_str());
            if (!color.empty()) Note(board[segment], color, at);
          }
        }
      }
      while (PPUCSwitchState* s = ppuc->GetNextSwitchState()) delete s;
      std::this_thread::sleep_for(std::chrono::milliseconds(3));
    }
  };
  auto name = [&](const char* text, int value = 1) {
    ppuc->TriggerEvent(EVENT_SOURCE_EFFECT, HashNamedTriggerId(text), value);
  };

  // Changes at least 100 ms apart, so that the order is never a matter of a
  // few milliseconds on the bus.
  ppuc->SetLampState(40, 0);  // off already: nothing
  name("Attract");
  run(150);
  name("Jackpot");  // twice 300 ms, over Attract; segment 1 for ever
  run(150);
  name("Equal");         // lower than Jackpot: lost
  sim.Switch(11, true);  // so is this
  run(150);
  name("Second");  // lost as well
  run(500);        // Attract again
  sim.Switch(11, false);
  name("Second");
  run(150);
  name("Equal");  // not higher than Second
  run(150);
  sim.Switch(11, true);
  run(500);  // Second again, not Attract
  sim.Switch(11, false);
  ppuc->SetLampState(40, 1);  // Jackpot holds segment 1
  run(150);
  sim.Switch(30, true);
  run(150);
  name("Both");  // the same effect again, by its name: goes on
  run(300);
  sim.Switch(30, false);
  run(150);
  name("Value", 1);  // another value
  run(150);
  name("Value", 2);  // three times 300 ms
  run(1200);
  name("Both");
  run(500);
  sim.Switch(31, true);
  run(400);

  {
    std::lock_guard<std::mutex> lock(mutex);
    for (const auto& [segment, changes] : cpuRaw) {
      for (const auto& [when, color] : changes) {
        Note(cpu[segment], color,
             static_cast<int>(
                 std::chrono::duration_cast<std::chrono::milliseconds>(when -
                                                                       start)
                     .count()));
      }
    }
  }
  ppuc->Disconnect();

  for (auto& [segment, seen] : board) seen = WithoutBlinks(seen);

  // The script did what its comments say, so equal does not mean both empty.
  CHECK(cpu[0].size() == 6);
  CHECK(cpu[1].size() == 1);
  REQUIRE(cpu[2].size() == 9);
  CHECK(cpu[2][7].color == "540000");  // the other board's switch
  cpu[2].resize(7);
  for (int segment = 0; segment < 3; ++segment) {
    INFO("segment " << segment << "\nIO board:\n" << Text(board[segment])
                    << "PPUC/CPU:\n" << Text(cpu[segment]));
    REQUIRE(board[segment].size() == cpu[segment].size());
    for (size_t i = 0; i < cpu[segment].size(); ++i) {
      CHECK(board[segment][i].color == cpu[segment][i].color);
      CHECK(std::abs(board[segment][i].ms - cpu[segment][i].ms) < 150);
    }
  }
}

#endif

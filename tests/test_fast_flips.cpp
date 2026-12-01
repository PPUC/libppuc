// Tests for switching single outputs' board-local fast-flip at runtime
// (FastFlipTable, PPUC::SetFastFlipEnabled; io-boards EVENT_SOURCE_FAST_FLIP).
//
// A trigger is never answered. What is off has to reach a board that missed
// it - a resync, a lost frame - or a jet keeps firing through a mode that
// switched it off, and a flipper the host drives fires from its own button as
// well.

#include <chrono>

#include "ConfigFixture.h"
#include "FastFlips.h"

using ppuc::FastFlipTable;
using ppuc_test::CaptureStdout;
using ppuc_test::TempYaml;
using ppuc_test::ValidConfig;

namespace {

using Due = std::vector<std::pair<uint16_t, bool>>;
const FastFlipTable::Clock::time_point kStart{std::chrono::seconds(100)};

}  // namespace

TEST_CASE("nothing goes out while every fast-flip is on") {
  FastFlipTable table;
  CHECK(table.TakeDue(kStart).empty());
  CHECK_FALSE(table.Set(11, true));
  CHECK(table.TakeDue(kStart).empty());
}

TEST_CASE("a change goes out once, at once") {
  FastFlipTable table;
  CHECK(table.Set(11, false));
  CHECK_FALSE(table.Set(11, false));
  CHECK(table.TakeDue(kStart) == Due{{11, false}});
  CHECK(table.TakeDue(kStart + std::chrono::milliseconds(10)).empty());
  CHECK_FALSE(table.IsEnabled(11));

  CHECK(table.Set(11, true));
  CHECK(table.TakeDue(kStart + std::chrono::milliseconds(20)) == Due{{11, true}});
  CHECK(table.IsEnabled(11));
}

TEST_CASE("what is off is repeated about once a second, and on is not") {
  FastFlipTable table;
  table.Set(11, false);
  table.Set(12, false);
  table.TakeDue(kStart);
  CHECK(table.TakeDue(kStart + std::chrono::milliseconds(999)).empty());
  CHECK(table.TakeDue(kStart + std::chrono::milliseconds(1000)) ==
        Due{{11, false}, {12, false}});

  table.Set(12, true);
  CHECK(table.TakeDue(kStart + std::chrono::milliseconds(1100)) == Due{{12, true}});
  CHECK(table.TakeDue(kStart + std::chrono::milliseconds(2000)) == Due{{11, false}});
}

TEST_CASE("a resync sends everything that is off at once") {
  FastFlipTable table;
  table.Set(13, false);
  table.TakeDue(kStart);
  table.MarkResendDue();
  CHECK(table.TakeDue(kStart + std::chrono::milliseconds(5)) == Due{{13, false}});
  CHECK(table.TakeDue(kStart + std::chrono::milliseconds(6)).empty());
}

TEST_CASE("a change is not sent twice when the repeat falls due with it") {
  FastFlipTable table;
  CHECK(table.Set(11, false));
  CHECK(table.Set(12, false));
  CHECK(table.TakeDue(kStart) == Due{{11, false}, {12, false}});
}

TEST_CASE("a reset forgets what was off") {
  FastFlipTable table;
  table.Set(11, false);
  table.Reset();
  CHECK(table.IsEnabled(11));
  CHECK(table.TakeDue(kStart).empty());
}

TEST_CASE("only a coil with a fastFlipSwitch can have it switched") {
  const auto yaml = ValidConfig() + R"YAML(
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
    fastFlipSwitch: 12
    type: coil
  -
    description: 'Outhole'
    board: 2
    port: 18
    number: 7
    power: 255
    minPulseTime: 20
    maxPulseTime: 120
    holdPower: 0
    holdPowerActivationTime: 0
    fastFlipSwitch: 0
    type: coil
)YAML";
  TempYaml file(yaml);
  CaptureStdout([&] {
    PPUC ppuc;
    ppuc.LoadConfiguration(file.path());
    CHECK(ppuc.IsFastFlipEnabled(11));
    CHECK(ppuc.SetFastFlipEnabled(11, false));
    CHECK_FALSE(ppuc.IsFastFlipEnabled(11));
    CHECK(ppuc.SetFastFlipEnabled(11, true));
    CHECK(ppuc.IsFastFlipEnabled(11));
    CHECK_FALSE(ppuc.SetFastFlipEnabled(7, false));
    CHECK_FALSE(ppuc.SetFastFlipEnabled(99, false));
    CHECK(ppuc.IsFastFlipEnabled(7));
  });
}

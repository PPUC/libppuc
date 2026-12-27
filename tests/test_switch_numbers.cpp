// PinMAME's cabinet switch numbers, 0 and below, in io-boards.yaml.

#include "../src/Platforms.h"
#include "../src/SwitchNumbers.h"
#include "ConfigFixture.h"

using ppuc_test::LoadAndCaptureError;
using ppuc_test::ValidConfig;

namespace {

std::string WithSwitch(const std::string& number) {
  return ValidConfig() +
         "  - {description: 'Service', number: " + number +
         ", board: 1, port: 5, debounce: 5, debounceMode: standard}\n";
}

}  // namespace

TEST_CASE("a cabinet switch has the number of the VPX scripts") {
  // A SAM's Select, Plus, Back and tilt.
  for (const char* number : {"0", "-1", "-3", "-7", "-15"}) {
    CAPTURE(number);
    CHECK(LoadAndCaptureError(WithSwitch(number)).empty());
  }
  CHECK_FALSE(LoadAndCaptureError(WithSwitch("-16")).empty());
  CHECK_FALSE(LoadAndCaptureError(WithSwitch("tilt")).empty());
}

TEST_CASE("switch groups name a cabinet switch by either number") {
  ppuc_test::TempYaml file(WithSwitch("-1") +
                           "switchGroups:\n  service: {switches: [-1, 242]}\n");
  PPUC controller;
  ppuc_test::CaptureStdout([&] { controller.LoadConfiguration(file.path()); });
  const auto& groups = controller.GetSwitchGroups();
  REQUIRE(groups.count("service") == 1);
  CHECK(groups.at("service") == std::vector<uint16_t>{241, 242});
}

TEST_CASE("the cabinet numbers fold as ppuc unfolds them") {
  CHECK(ppuc::FromPinmameSwitch(0) == 240);
  CHECK(ppuc::FromPinmameSwitch(-1) == 241);
  CHECK(ppuc::FromPinmameSwitch(-7) == 247);
  CHECK_FALSE(ppuc::IsPinmameCabinetSwitch(1));
  CHECK_FALSE(ppuc::IsPinmameCabinetSwitch(-16));
}

TEST_CASE("platforms by name") {
  CHECK(ppuc::PlatformFromName("WPC") == PLATFORM_WPC);
  CHECK(ppuc::PlatformFromName("SAM") == PLATFORM_SAM);
  CHECK(ppuc::PlatformFromName("SPIKE1") == PLATFORM_SPIKE1);
  CHECK(ppuc::PlatformFromName("NUOVA") == PLATFORM_NUOVA);
  CHECK(ppuc::PlatformFromName("HANKIN") == PLATFORM_HANKIN);
  CHECK(ppuc::PlatformFromName("GAMEPLAN") == PLATFORM_GAMEPLAN);
  CHECK(ppuc::PlatformFromName("ATARI2") == PLATFORM_ATARI2);
  CHECK(ppuc::PlatformFromName("ALVING") == PLATFORM_ALVING);
  CHECK(ppuc::PlatformFromName("SPINBALL") == PLATFORM_SPINBALL);
  CHECK(ppuc::PlatformFromName("TAITO") == PLATFORM_TAITO);
  CHECK(ppuc::PlatformFromName("PLAYMATIC1") == PLATFORM_PLAYMATIC1);
  CHECK(ppuc::PlatformFromName("INDER1") == PLATFORM_INDER1);
  CHECK(ppuc::PlatformFromName("PEYPER") == PLATFORM_PEYPER);
  CHECK(ppuc::PlatformFromName("CICPLAY") == PLATFORM_CICPLAY);
  CHECK(ppuc::PlatformFromName("LTD3") == PLATFORM_LTD3);
  // The numbers themselves count: ppuc's GameOnHold.h and MadeGameOn.h repeat
  // them.
  CHECK(ppuc::PlatformFromName("PLAYMATIC2") == 46);
  CHECK(ppuc::PlatformFromName("PLAYMATIC4") == 47);
  CHECK(ppuc::PlatformFromName("ZAC1") == 48);
  CHECK(ppuc::PlatformFromName("ZAC2") == 49);
  CHECK(ppuc::PlatformFromName("INDER2") == 54);
  CHECK(ppuc::PlatformFromName("MAC") == 56);
  CHECK(ppuc::PlatformFromName("something else") == PLATFORM_SYS11);
}

TEST_CASE("every platform has a name and a number of its own") {
  for (const ppuc::PlatformName& platform : ppuc::kPlatformNames) {
    int names = 0;
    int numbers = 0;
    for (const ppuc::PlatformName& other : ppuc::kPlatformNames) {
      if (std::string(platform.name) == other.name) ++names;
      if (platform.platform == other.platform) ++numbers;
    }
    CAPTURE(platform.name);
    CHECK(names == 1);
    CHECK(numbers == 1);
  }
}

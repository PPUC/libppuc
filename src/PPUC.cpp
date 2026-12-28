#include "PPUC.h"

#include <chrono>
#include <map>
#include <thread>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>

#include "Adafruit_NeoPixel.h"
#include "CpuLeds.h"
#include "LampMixer.h"
#include "LedEffects.h"
#include "Platforms.h"
#include "RS485Comm.h"
#include "SwitchNumbers.h"
#include "io-boards/PPUCBoardTypes.h"
#include "io-boards/PPUCProtocolV2.h"
#include "io-boards/Event.h"
#include "io-boards/SwitchMatrixTiming.h"
#include "io-boards/PPUCPlatforms.h"

namespace {

// The first io-boards firmware that knows kAdminGiProgram, as
// PPUCBoardVersion::FirmwareOrdinal() orders versions.
constexpr uint32_t kGiProgramFirmwareOrdinal = (0u << 16) | (5u << 8) | 9u;
// The first that knows EVENT_SOURCE_FAST_FLIP. An older board drops it, and
// the output keeps firing from its switch.
constexpr uint32_t kFastFlipFirmwareOrdinal = (0u << 16) | (5u << 8) | 10u;
// The first that knows kAdminLampColor. An older board resyncs its parser on
// it, like on a GI program.
constexpr uint32_t kLampColorFirmwareOrdinal = (0u << 16) | (5u << 8) | 11u;
// The first that knows LED_TYPE_RGB_LAMPS. An older board ignores such an LED,
// which stays dark.
constexpr uint32_t kRgbLampsFirmwareOrdinal = (0u << 16) | (5u << 8) | 16u;

std::string FormatYamlLocation(const YAML::Mark& mark) {
  if (mark.is_null()) {
    return "unknown location";
  }

  std::stringstream ss;
  ss << "line " << (mark.line + 1) << ", column " << (mark.column + 1);
  return ss.str();
}

const char* LedConfigBlockName(uint32_t type) {
  switch (type) {
    case LED_TYPE_LAMP:
      return "ledStripes.lamps";
    case LED_TYPE_FLASHER:
      return "ledStripes.flashers";
    case LED_TYPE_GI:
      return "ledStripes.gi";
    default:
      return "ledStripes.<unknown>";
  }
}

uint8_t ResolveLedTypeValue(const std::string& type) {
  if (type == "RGB") return NEO_RGB;
  if (type == "RBG") return NEO_RBG;
  if (type == "GRB") return NEO_GRB;
  if (type == "GBR") return NEO_GBR;
  if (type == "BRG") return NEO_BRG;
  if (type == "BGR") return NEO_BGR;

  if (type == "WRGB") return NEO_WRGB;
  if (type == "WRBG") return NEO_WRBG;
  if (type == "WGRB") return NEO_WGRB;
  if (type == "WGBR") return NEO_WGBR;
  if (type == "WBRG") return NEO_WBRG;
  if (type == "WBGR") return NEO_WBGR;

  if (type == "RWGB") return NEO_RWGB;
  if (type == "RWBG") return NEO_RWBG;
  if (type == "RGWB") return NEO_RGWB;
  if (type == "RGBW") return NEO_RGBW;
  if (type == "RBWG") return NEO_RBWG;
  if (type == "RBGW") return NEO_RBGW;

  if (type == "GWRB") return NEO_GWRB;
  if (type == "GWBR") return NEO_GWBR;
  if (type == "GRWB") return NEO_GRWB;
  if (type == "GRBW") return NEO_GRBW;
  if (type == "GBWR") return NEO_GBWR;
  if (type == "GBRW") return NEO_GBRW;

  if (type == "BWRG") return NEO_BWRG;
  if (type == "BWGR") return NEO_BWGR;
  if (type == "BRWG") return NEO_BRWG;
  if (type == "BRGW") return NEO_BRGW;
  if (type == "BGWR") return NEO_BGWR;
  if (type == "BGRW") return NEO_BGRW;

  return 0;
}

std::string OptionalStringField(const YAML::Node& node, const char* field) {
  try {
    if (node && node[field]) {
      return node[field].as<std::string>();
    }
  } catch (const YAML::Exception&) {
  }
  return "";
}

std::string ConfigItemContext(const YAML::Node& item, const std::string& path) {
  std::stringstream ss;
  ss << path;

  const std::string description = OptionalStringField(item, "description");
  if (!description.empty()) {
    ss << ", description '" << description << "'";
  }

  ss << " (" << FormatYamlLocation(item.Mark()) << ")";
  return ss.str();
}

std::string LedConfigItemContext(const YAML::Node& item, uint32_t type,
                                 uint8_t board, uint32_t port,
                                 size_t itemIndex) {
  std::stringstream ss;
  ss << LedConfigBlockName(type) << "[" << itemIndex << "]"
     << " on board " << static_cast<unsigned>(board) << ", port " << port;

  const std::string description = OptionalStringField(item, "description");
  if (!description.empty()) {
    ss << ", description '" << description << "'";
  }

  ss << " (" << FormatYamlLocation(item.Mark()) << ")";
  return ss.str();
}

void RequireYamlNode(const YAML::Node& node, const std::string& path) {
  if (!node) {
    throw std::runtime_error("invalid YAML configuration: missing required '" +
                             path + "'");
  }
}

template <typename T>
T ReadRequiredYamlField(const YAML::Node& item, const char* field,
                        const std::string& context) {
  const YAML::Node value = item[field];
  if (!value) {
    throw std::runtime_error("invalid YAML configuration: " + context +
                             " is missing required field '" + field + "'");
  }

  try {
    return value.as<T>();
  } catch (const YAML::Exception& e) {
    throw std::runtime_error("invalid YAML configuration: " + context +
                             " has invalid field '" + field + "' at " +
                             FormatYamlLocation(value.Mark()) + ": " +
                             e.what());
  }
}

uint32_t ParseRequiredHexColorField(const YAML::Node& item, const char* field,
                                    const std::string& context) {
  std::string value =
      ReadRequiredYamlField<std::string>(item, field, context);
  if (!value.empty() && value[0] == '#') {
    value.erase(0, 1);
  }

  uint32_t color = 0;
  std::stringstream ss;
  ss << std::hex << value;
  ss >> color;
  if (ss.fail() || !ss.eof()) {
    throw std::runtime_error("invalid YAML configuration: " + context +
                             " has invalid field '" + field +
                             "': expected hexadecimal color, got '" + value +
                             "'");
  }
  return color;
}

uint32_t ParseHexColorValue(const YAML::Node& value,
                            const std::string& context) {
  std::string text = value.as<std::string>();
  if (!text.empty() && text[0] == '#') {
    text.erase(0, 1);
  }

  uint32_t color = 0;
  std::stringstream ss;
  ss << std::hex << text;
  ss >> color;
  if (ss.fail() || !ss.eof()) {
    throw std::runtime_error("invalid YAML configuration: " + context +
                             " expected hexadecimal color, got '" + text +
                             "'");
  }
  return color;
}

void ValidateLedEffectColorFields(const YAML::Node& effect,
                                  const std::string& effectPath) {
  const std::string context = ConfigItemContext(effect, effectPath);
  const YAML::Node colors = effect["colors"];
  if (!colors || !colors.IsSequence() || colors.size() == 0 ||
      colors.size() > 3) {
    throw std::runtime_error("invalid YAML configuration: " + context +
                             " field 'colors' must contain 1 to 3 "
                             "hexadecimal colors");
  }

  for (std::size_t i = 0; i < colors.size(); ++i) {
    ParseHexColorValue(colors[i],
                       context + " field 'colors[" + std::to_string(i) +
                           "]'");
  }
}

std::array<uint32_t, 3> BuildLedEffectColors(const YAML::Node& effect,
                                             const std::string& context) {
  std::array<uint32_t, 3> colors = {0, 0, 0};
  const YAML::Node colorNodes = effect["colors"];
  for (std::size_t i = 0; i < colorNodes.size() && i < colors.size(); ++i) {
    colors[i] = ParseHexColorValue(
        colorNodes[i], context + " field 'colors[" + std::to_string(i) +
                           "]'");
  }

  return colors;
}

uint32_t BuildWs2812FxOptions(const YAML::Node& effect) {
  uint32_t options = 0;
  if (effect["reverse"] && effect["reverse"].as<uint32_t>() != 0) {
    options |= 0x80u;
  }
  if (effect["gamma"] && effect["gamma"].as<bool>()) {
    options |= 0x08u;
  }
  if (effect["fadeRate"]) {
    options |= (effect["fadeRate"].as<uint32_t>() & 0x07u) << 4;
  }
  if (effect["size"]) {
    options |= (effect["size"].as<uint32_t>() & 0x03u) << 1;
  }
  if (effect["options"]) {
    options |= effect["options"].as<uint32_t>() & 0xFFu;
  }
  return options;
}

template <typename T>
void ValidateRequiredField(const YAML::Node& item, const std::string& path,
                           const char* field) {
  ReadRequiredYamlField<T>(item, field, ConfigItemContext(item, path));
}

template <typename T>
void ValidateOptionalField(const YAML::Node& item, const std::string& path,
                           const char* field) {
  const YAML::Node value = item[field];
  if (!value) {
    return;
  }

  try {
    value.as<T>();
  } catch (const YAML::Exception& e) {
    throw std::runtime_error("invalid YAML configuration: " +
                             ConfigItemContext(item, path) +
                             " has invalid field '" + field + "' at " +
                             FormatYamlLocation(value.Mark()) + ": " +
                             e.what());
  }
}

void ValidateRequiredSequence(const YAML::Node& node,
                              const std::string& path) {
  RequireYamlNode(node, path);
  if (!node.IsSequence()) {
    throw std::runtime_error("invalid YAML configuration: '" + path +
                             "' must be a list at " +
                             FormatYamlLocation(node.Mark()));
  }
}

void ValidateOptionalSequence(const YAML::Node& node,
                              const std::string& path) {
  if (!node) {
    return;
  }
  if (node.IsMap() && node.size() == 0) {
    return;
  }
  if (!node.IsSequence()) {
    throw std::runtime_error("invalid YAML configuration: '" + path +
                             "' must be a list at " +
                             FormatYamlLocation(node.Mark()));
  }
}

// How many switches may stop one output.
//
// Two is what the hardware asks for and what the firmware stores: one
// end-of-stroke contact on a flipper, one switch at each end of a motor's
// travel. Rejecting a third here rather than letting the board silently drop
// it - a stop switch nobody notices is missing is a stop that does not happen.
constexpr size_t kMaxStopSwitchesPerOutput = 2;

// A ROM varying a motor's speed. Nothing but a motor is scaled on the board: a
// coil at part of its power would just be a coil that does not work.
void ValidateRomSpeed(const YAML::Node& item, const std::string& itemPath) {
  ValidateOptionalField<bool>(item, itemPath, "romSpeed");
  if (item["romSpeed"] && item["romSpeed"].as<bool>() &&
      item["type"].as<std::string>() != "motor") {
    throw std::runtime_error("invalid YAML configuration: '" + itemPath +
                             ".romSpeed' is only for a motor at " + itemPath);
  }
}

// Defined below, next to ResolvePwmType which it depends on.
uint32_t ResolvePwmType(const std::string& type);
bool HoldsWhileSwitchClosed(const YAML::Node& item);

// How long the board keeps a solenoid or motor off after every activation
// (io-boards CONFIG_TOPIC_COOL_DOWN_TIME, firmware 0.5.12). It protects a coil
// the ROM or the rules fire again and again. Never on a flipper winding: a
// player presses again at once, and the board would ignore the press.
void ValidateCoolDown(const YAML::Node& item, const std::string& itemPath) {
  ValidateOptionalField<uint32_t>(item, itemPath, "coolDownTime");
  if (!item["coolDownTime"]) {
    return;
  }
  const uint32_t coolDown = item["coolDownTime"].as<uint32_t>();
  if (coolDown > 0xFFFF) {
    throw std::runtime_error("invalid YAML configuration: '" + itemPath +
                             ".coolDownTime' is more than 65535 ms at " +
                             FormatYamlLocation(item["coolDownTime"].Mark()));
  }
  if (coolDown == 0) {
    return;
  }
  // By the board's type, as the output is sent: the config tool writes a coil
  // as "coil", which resolves to a solenoid like any other unknown name.
  const uint32_t type = ResolvePwmType(item["type"].as<std::string>());
  if (type != PWM_TYPE_SOLENOID && type != PWM_TYPE_MOTOR) {
    throw std::runtime_error("invalid YAML configuration: '" + itemPath +
                             ".coolDownTime' is only for a solenoid or a motor at " +
                             FormatYamlLocation(item["coolDownTime"].Mark()));
  }
  if (HoldsWhileSwitchClosed(item)) {
    throw std::runtime_error(
        "invalid YAML configuration: '" + itemPath +
        ".coolDownTime' is refused on a flipper winding, which a player fires "
        "again at once, at " +
        FormatYamlLocation(item["coolDownTime"].Mark()));
  }
}

void ValidateStopSwitches(const YAML::Node& item, const std::string& itemPath) {
  const YAML::Node& node = item["stopSwitches"];
  if (!node) {
    return;
  }
  if (node.IsMap() && node.size() == 0) {
    return;
  }
  if (!node.IsSequence()) {
    throw std::runtime_error("invalid YAML configuration: '" + itemPath +
                             ".stopSwitches' must be a list of switch numbers at " +
                             FormatYamlLocation(node.Mark()));
  }
  if (node.size() > kMaxStopSwitchesPerOutput) {
    throw std::runtime_error(
        "invalid YAML configuration: '" + itemPath + ".stopSwitches' has " +
        std::to_string(node.size()) + " entries; at most " +
        std::to_string(kMaxStopSwitchesPerOutput) +
        " switches can stop one output at " + FormatYamlLocation(node.Mark()));
  }
  for (size_t i = 0; i < node.size(); ++i) {
    try {
      node[i].as<uint32_t>();
    } catch (const YAML::Exception&) {
      throw std::runtime_error(
          "invalid YAML configuration: '" + itemPath + ".stopSwitches[" +
          std::to_string(i) + "]' must be a switch number at " +
          FormatYamlLocation(node[i].Mark()));
    }
  }
}

std::vector<uint32_t> ReadStopSwitches(const YAML::Node& item) {
  std::vector<uint32_t> numbers;
  const YAML::Node& node = item["stopSwitches"];
  if (!node || !node.IsSequence()) {
    return numbers;
  }
  for (size_t i = 0; i < node.size() && i < kMaxStopSwitchesPerOutput; ++i) {
    numbers.push_back(node[i].as<uint32_t>());
  }
  return numbers;
}

bool HasSequenceItems(const YAML::Node& node) {
  return node && node.IsSequence();
}

void ValidateRequiredMap(const YAML::Node& node, const std::string& path) {
  RequireYamlNode(node, path);
  if (!node.IsMap()) {
    throw std::runtime_error("invalid YAML configuration: '" + path +
                             "' must be a map at " +
                             FormatYamlLocation(node.Mark()));
  }
}

void ValidateEffectModeField(const YAML::Node& item, const std::string& path,
                             const char* field) {
  const YAML::Node value = item[field];
  if (!value) {
    throw std::runtime_error("invalid YAML configuration: " +
                             ConfigItemContext(item, path) +
                             " is missing required field '" + field + "'");
  }

  try {
    value.as<std::string>();
  } catch (const YAML::Exception& e) {
    throw std::runtime_error("invalid YAML configuration: " +
                             ConfigItemContext(item, path) +
                             " has invalid field '" + field + "' at " +
                             FormatYamlLocation(value.Mark()) + ": " +
                             e.what());
  }
}

template <typename Callback>
void ValidateOptionalItems(const YAML::Node& parent, const char* field,
                           const std::string& parentPath,
                           Callback callback) {
  const YAML::Node items = parent[field];
  const std::string path = parentPath + "." + field;
  ValidateOptionalSequence(items, path);
  if (!HasSequenceItems(items)) {
    return;
  }

  size_t index = 0;
  for (YAML::Node item : items) {
    const std::string itemPath =
        path + "[" + std::to_string(index++) + "]";
    ValidateRequiredMap(item, itemPath);
    callback(item, itemPath);
  }
}

// An LED that follows three lamps, one for each of its colors. What makes it
// one is any of the three keys, so that a forgotten one is reported.
bool FollowsThreeLamps(const YAML::Node& led) {
  return led["red"] || led["green"] || led["blue"];
}

struct RgbLamps {
  uint32_t red, green, blue;
};

// Such an LED whose color comes from the levels of its lamps, not from their
// on and off: one lamp to its board, with a color libppuc sends.
bool MixesColors(const YAML::Node& led) {
  return FollowsThreeLamps(led) && led["mixColors"] &&
         led["mixColors"].as<bool>();
}

RgbLamps ReadRgbLamps(const YAML::Node& led) {
  return {led["red"].as<uint32_t>(), led["green"].as<uint32_t>(),
          led["blue"].as<uint32_t>()};
}

// The LEDs that light with a lamp of their own.
void ValidateLedConfigItem(const YAML::Node& item,
                           const std::string& itemPath) {
  ValidateRequiredField<std::string>(item, itemPath, "description");
  ValidateRequiredField<uint32_t>(item, itemPath, "number");
  ValidateRequiredField<uint32_t>(item, itemPath, "ledNumber");
  ParseRequiredHexColorField(item, "color", ConfigItemContext(item, itemPath));
  if (item["mixColors"]) {
    throw std::runtime_error("invalid YAML configuration: " +
                             ConfigItemContext(item, itemPath) +
                             " has 'mixColors' without red, green and blue");
  }
}

void ValidateRgbLampsItem(const YAML::Node& item, const std::string& itemPath) {
  const std::string context = ConfigItemContext(item, itemPath);
  ValidateRequiredField<std::string>(item, itemPath, "description");
  ValidateRequiredField<uint32_t>(item, itemPath, "ledNumber");
  ValidateRequiredField<uint32_t>(item, itemPath, "red");
  ValidateRequiredField<uint32_t>(item, itemPath, "green");
  ValidateRequiredField<uint32_t>(item, itemPath, "blue");
  const RgbLamps lamps = ReadRgbLamps(item);
  if (lamps.red == 0 || lamps.green == 0 || lamps.blue == 0) {
    throw std::runtime_error("invalid YAML configuration: " + context +
                             ": lamp number 0 is not a lamp");
  }
  ValidateOptionalField<bool>(item, itemPath, "mixColors");
  // Both would be dropped without a word.
  if (item["number"]) {
    throw std::runtime_error("invalid YAML configuration: " + context +
                             " has 'number' beside red, green and blue: an LED "
                             "follows one lamp or three");
  }
  if (item["color"]) {
    throw std::runtime_error("invalid YAML configuration: " + context +
                             " has 'color' beside red, green and blue: its "
                             "three lamps are its color");
  }
}

void ValidateLedConfigBlock(const YAML::Node& ledStripe, const char* field,
                            const std::string& ledStripePath) {
  ValidateOptionalItems(ledStripe, field, ledStripePath, ValidateLedConfigItem);
}

// The lamps of a string: LEDs with a lamp of their own, and LEDs that follow
// three. The board mixes such an LED itself, so nothing else may light it.
void ValidateLedLamps(const YAML::Node& ledStripe,
                      const std::string& ledStripePath) {
  std::map<uint32_t, std::string> rgbLeds;
  ValidateOptionalItems(
      ledStripe, "lamps", ledStripePath,
      [&rgbLeds](const YAML::Node& item, const std::string& itemPath) {
        if (!FollowsThreeLamps(item)) {
          ValidateLedConfigItem(item, itemPath);
          return;
        }
        ValidateRgbLampsItem(item, itemPath);
        rgbLeds.emplace(item["ledNumber"].as<uint32_t>(), itemPath);
      });
  if (rgbLeds.empty()) {
    return;
  }
  for (const char* field : {"lamps", "flashers", "gi"}) {
    ValidateOptionalItems(
        ledStripe, field, ledStripePath,
        [&rgbLeds](const YAML::Node& item, const std::string& itemPath) {
          const uint32_t led = item["ledNumber"].as<uint32_t>();
          const auto rgb = rgbLeds.find(led);
          if (rgb != rgbLeds.end() && rgb->second != itemPath) {
            throw std::runtime_error(
                "invalid YAML configuration: " +
                ConfigItemContext(item, itemPath) + " lights LED " +
                std::to_string(led) + ", which follows three lamps (" +
                rgb->second + ")");
          }
        });
  }
}

void ValidateNamedEffectTriggerFields(const YAML::Node& effect,
                                      const std::string& effectPath) {
  ValidateOptionalField<std::string>(effect, effectPath, "name");
  ValidateOptionalField<uint32_t>(effect, effectPath, "value");

  const YAML::Node simpleTrigger = effect["simpleTrigger"];
  if (simpleTrigger) {
    ValidateRequiredMap(simpleTrigger, effectPath + ".simpleTrigger");
    ValidateRequiredField<std::string>(simpleTrigger,
                                       effectPath + ".simpleTrigger",
                                       "source");
    ValidateRequiredField<uint32_t>(simpleTrigger,
                                    effectPath + ".simpleTrigger", "number");
    ValidateRequiredField<uint32_t>(simpleTrigger,
                                    effectPath + ".simpleTrigger", "value");
    const std::string source = simpleTrigger["source"].as<std::string>();
    if (source != "switch" && source != "lamp" && source != "light") {
      throw std::runtime_error(
          "invalid YAML configuration: " + effectPath +
          ".simpleTrigger.source must be 'switch' or 'lamp', got '" + source +
          "' at " + FormatYamlLocation(simpleTrigger["source"].Mark()));
    }
    const uint32_t value = simpleTrigger["value"].as<uint32_t>();
    if (value > 1) {
      throw std::runtime_error(
          "invalid YAML configuration: " + effectPath +
          ".simpleTrigger.value must be 0 or 1 at " +
          FormatYamlLocation(simpleTrigger["value"].Mark()));
    }
  }
}

// What a LED string has on an IO board and on the PPUC/CPU alike.
void ValidateLedSegmentsAndEffects(const YAML::Node& ledStripe,
                                   const std::string& path) {
  ValidateOptionalItems(
      ledStripe, "segments", path,
      [](const YAML::Node& segment, const std::string& segmentPath) {
        ValidateRequiredField<uint32_t>(segment, segmentPath, "number");
        ValidateRequiredField<uint32_t>(segment, segmentPath, "from");
        ValidateRequiredField<uint32_t>(segment, segmentPath, "to");
      });

  ValidateOptionalItems(
      ledStripe, "effects", path,
      [](const YAML::Node& effect, const std::string& effectPath) {
        ValidateRequiredField<uint32_t>(effect, effectPath, "segment");
        ValidateLedEffectColorFields(effect, effectPath);
        ValidateRequiredField<uint32_t>(effect, effectPath, "duration");
        ValidateEffectModeField(effect, effectPath, "effect");
        ValidateRequiredField<uint32_t>(effect, effectPath, "reverse");
        ValidateOptionalField<uint32_t>(effect, effectPath, "fadeRate");
        ValidateOptionalField<bool>(effect, effectPath, "gamma");
        ValidateOptionalField<uint32_t>(effect, effectPath, "size");
        ValidateOptionalField<uint32_t>(effect, effectPath, "options");
        ValidateRequiredField<uint32_t>(effect, effectPath, "speed");
        ValidateRequiredField<uint32_t>(effect, effectPath, "mode");
        ValidateRequiredField<uint32_t>(effect, effectPath, "priority");
        ValidateRequiredField<int16_t>(effect, effectPath, "repeat");
        ValidateNamedEffectTriggerFields(effect, effectPath);
      });
}

uint32_t ResolveLedEffectMode(const YAML::Node& node);

// The four LED channels of the PPUC/CPU's RP2350, as port numbers.
constexpr uint32_t kFirstCpuLedPort = 21;
constexpr uint32_t kLastCpuLedPort = 24;
// MAX_NUM_SEGMENTS of WS2812FX.
constexpr size_t kMaxCpuLedSegments = 10;

[[noreturn]] void ThrowCpuLedError(const YAML::Node& item,
                                   const std::string& path,
                                   const std::string& what) {
  throw std::runtime_error("invalid YAML configuration: " + path + " " + what +
                           " at " + FormatYamlLocation(item.Mark()));
}

// The strings on the PPUC/CPU. Checked harder than those of a board: what is
// wrong here would be dropped without a word on the way to the LEDs.
void ValidateCpuLedStripes(const YAML::Node& config) {
  std::set<uint32_t> ports;
  ValidateOptionalItems(
      config, "cpuLedStripes", "root",
      [&ports](const YAML::Node& item, const std::string& path) {
        if (item["board"]) {
          ThrowCpuLedError(item, path,
                           "must not name a 'board': these strings hang on "
                           "the PPUC/CPU, those of a board belong in "
                           "ledStripes");
        }
        for (const char* field : {"lamps", "flashers", "gi"}) {
          if (item[field] && item[field].size() > 0) {
            ThrowCpuLedError(
                item, path,
                std::string("has '") + field +
                    "': the PPUC/CPU only plays effects. Assign single LEDs "
                    "on an IO board, or let a lamp trigger an effect on a "
                    "segment of one LED");
          }
        }

        ValidateRequiredField<uint32_t>(item, path, "port");
        const uint32_t port = item["port"].as<uint32_t>();
        if (port < kFirstCpuLedPort || port > kLastCpuLedPort) {
          ThrowCpuLedError(item, path,
                           "port " + std::to_string(port) +
                               " is not a LED port of the PPUC/CPU (21 to 24)");
        }
        if (!ports.insert(port).second) {
          ThrowCpuLedError(item, path,
                           "port " + std::to_string(port) +
                               " already has another string");
        }
        ValidateRequiredField<std::string>(item, path, "ledType");
        if (ResolveLedTypeValue(item["ledType"].as<std::string>()) == 0) {
          ThrowCpuLedError(item, path,
                           "ledType has unsupported value '" +
                               item["ledType"].as<std::string>() + "'");
        }
        ValidateRequiredField<uint32_t>(item, path, "brightness");
        if (item["brightness"].as<uint32_t>() > 255) {
          ThrowCpuLedError(item, path, "brightness must be 0 to 255");
        }
        ValidateRequiredField<uint32_t>(item, path, "amount");
        const uint32_t amount = item["amount"].as<uint32_t>();
        if (amount < 1 || amount > 0xFFFF) {
          ThrowCpuLedError(item, path, "amount must be 1 to 65535");
        }
        // They are about lamps, so they do nothing here.
        ValidateOptionalField<uint32_t>(item, path, "afterGlow");
        ValidateOptionalField<uint32_t>(item, path, "lightUp");

        ValidateLedSegmentsAndEffects(item, path);

        std::set<uint32_t> segments;
        if (HasSequenceItems(item["segments"])) {
          if (item["segments"].size() > kMaxCpuLedSegments) {
            ThrowCpuLedError(item, path, "has more than 10 segments");
          }
          for (const YAML::Node& segment : item["segments"]) {
            const uint32_t number = segment["number"].as<uint32_t>();
            const std::string label = "segment " + std::to_string(number);
            if (!segments.insert(number).second) {
              ThrowCpuLedError(segment, path, "has " + label + " twice");
            }
            const uint32_t to = segment["to"].as<uint32_t>();
            if (segment["from"].as<uint32_t>() > to) {
              ThrowCpuLedError(segment, path, label + " ends before it begins");
            }
            if (to >= amount) {
              ThrowCpuLedError(segment, path,
                               label + " goes to LED " + std::to_string(to) +
                                   ", the last one is " +
                                   std::to_string(amount - 1));
            }
          }
        } else {
          segments.insert(0);
        }

        if (!HasSequenceItems(item["effects"])) {
          return;
        }
        size_t index = 0;
        for (const YAML::Node& effect : item["effects"]) {
          const std::string effectPath =
              path + ".effects[" + std::to_string(index++) + "]";
          const uint32_t segment = effect["segment"].as<uint32_t>();
          if (segments.count(segment) == 0) {
            ThrowCpuLedError(effect, effectPath,
                             "is for segment " + std::to_string(segment) +
                                 ", which the string does not have");
          }
          if (ResolveLedEffectMode(effect["effect"]) > 0xFF) {
            ThrowCpuLedError(effect, effectPath,
                             "effect is not a WS2812FX mode");
          }
          if (effect["speed"].as<uint32_t>() > 0xFFFF) {
            ThrowCpuLedError(effect, effectPath, "speed must be 0 to 65535");
          }
          if (effect["repeat"].as<int16_t>() < -2) {
            ThrowCpuLedError(effect, effectPath,
                             "repeat must be -2, -1, 0 or a number of times");
          }
        }
      });
}

// The board type a `boards` entry names, or IO_16_8_1 when it names none.
uint8_t ConfiguredBoardType(const YAML::Node& board) {
  if (!board || !board["type"]) {
    return ppuc::v2::kBoardTypeIo16_8_1;
  }
  return ppuc::v2::BoardTypeFromName(
      board["type"].as<std::string>().c_str());
}

bool HasLampZero(const YAML::Node& config) {
  return ppuc::HasLampZero(
      ppuc::PlatformFromName(config["platform"].as<std::string>()));
}

[[noreturn]] void ThrowHardwareError(const YAML::Node& item,
                                     const std::string& path,
                                     const std::string& problem) {
  throw std::runtime_error("invalid YAML configuration: " +
                           ConfigItemContext(item, path) + ": " + problem);
}

// The end-of-stroke contact has one place in the configuration: stopSwitches
// on the power winding, which the board acts on.
//
// eosSwitch was added first, as a description of a dual-wound coil whose
// contact is also wired to an input. Nothing ever read it, while stopSwitches
// came a week later and is what cuts the winding. Two fields for one contact
// is how a game ends up with its EOS in the one that does nothing, so an
// eosSwitch is reported, and ignored.
//
// A dual-wound coil must not have a stop switch. Its contact hands over to the
// hold winding inside the coil, and the board cutting the one output it has
// would drop the flipper at the end of every stroke, then fire it again as the
// finger falls - five times per press, then wait for a release.
void ValidateEosFields(const YAML::Node& item, const std::string& itemPath) {
  if (item["eosSwitch"]) {
    printf(
        "PPUC: WARNING: %s has 'eosSwitch', which is not used. An "
        "end-of-stroke switch that should cut this output belongs in "
        "'stopSwitches'. At %s.\n",
        itemPath.c_str(), FormatYamlLocation(item["eosSwitch"].Mark()).c_str());
  }
  const bool dualWinding = item["dualWinding"] && item["dualWinding"].IsScalar() &&
                           item["dualWinding"].as<std::string>() == "true";
  const YAML::Node stops = item["stopSwitches"];
  if (dualWinding && stops && stops.IsSequence() && stops.size() > 0) {
    ThrowHardwareError(
        item, itemPath,
        "a dualWinding coil cannot have stopSwitches: its end-of-stroke "
        "contact switches the windings itself, and cutting the output would "
        "drop the flipper. A WPC Fliptronic flipper is a power winding with "
        "stopSwitches plus a separate holdWinding, not a dualWinding coil");
  }
}

std::string BoardLabel(uint8_t board, uint8_t type) {
  const char* name = ppuc::v2::BoardTypeName(type);
  return "board " + std::to_string(static_cast<unsigned>(board)) + " (" +
         (name ? name : "unknown") + ")";
}

// Checks every device against the hardware of the board it is configured on.
//
// A port in this file is a GPIO number, and what a GPIO is depends on the
// board: GPIO 19 is a coil driver on an IO_16_8_1, a matrix strobe on an
// IO_16x8_matrix and a lamp column on an Out_8x10. Nothing used to check, so a
// device on the wrong kind of pin was sent to the board and silently drove
// whatever was there. The firmware refuses these as well, from the same table
// (io-boards/PPUCBoardTypes.h); refusing here means the machine does not start
// half configured and the message says which entry is wrong.
void ValidateBoardHardware(const YAML::Node& config) {
  std::unordered_map<uint8_t, ppuc::board::Profile> profiles;

  size_t boardIndex = 0;
  for (YAML::Node board : config["boards"]) {
    const std::string path = "boards[" + std::to_string(boardIndex++) + "]";
    const uint8_t type = ConfiguredBoardType(board);
    if (type == ppuc::v2::kBoardTypeUnknown) {
      ThrowHardwareError(board, path,
                         "unknown board type '" +
                             board["type"].as<std::string>() + "'");
    }
    profiles[board["number"].as<uint8_t>()] = ppuc::board::profileFor(type);
  }

  // A device on a board `boards` does not list is judged as an IO_16_8_1, as
  // it always was.
  auto profileOf = [&profiles](uint8_t board) {
    const auto it = profiles.find(board);
    return it != profiles.end()
               ? it->second
               : ppuc::board::profileFor(ppuc::v2::kBoardTypeIo16_8_1);
  };

  // --- Switch matrix ------------------------------------------------------
  bool strobedMatrixInUse = false;
  uint8_t strobedMatrixBoard = 0;
  const YAML::Node switchMatrix = config["switchMatrix"];
  if (switchMatrix) {
    const uint8_t board = switchMatrix["board"].as<uint8_t>();
    const ppuc::board::Profile profile = profileOf(board);
    const std::string label = BoardLabel(board, profile.type);
    const uint8_t rows = switchMatrix["rows"].as<uint8_t>();
    uint32_t positions = 0;

    if (profile.has(ppuc::board::kCapStrobedSwitchMatrix)) {
      if (rows == 0 || rows > profile.strobedMatrix.maxReturns) {
        ThrowHardwareError(switchMatrix, "switchMatrix",
                           label + " supports 1 to " +
                               std::to_string(profile.strobedMatrix.maxReturns) +
                               " rows");
      }
      positions = static_cast<uint32_t>(profile.strobedMatrix.strobes) * rows;
      strobedMatrixInUse = HasSequenceItems(switchMatrix["switches"]);
      strobedMatrixBoard = board;
      if (switchMatrix["strobeTime"] || switchMatrix["readDelay"]) {
        ThrowHardwareError(switchMatrix, "switchMatrix",
                           label + " scans its matrix at its own clock; "
                                   "strobeTime and readDelay are for a "
                                   "4 column matrix");
      }
    } else if (profile.has(ppuc::board::kCapSwitchMatrix)) {
      if (rows >= 16 ||
          (profile.matrix.supportedRowsMask & (1u << rows)) == 0) {
        ThrowHardwareError(switchMatrix, "switchMatrix",
                           label + " supports a 4 column matrix with 4 or 8 "
                                   "rows");
      }
      positions = static_cast<uint32_t>(profile.matrix.columns) * rows;
      // How long a column is strobed and when the rows are read
      // (io-boards SwitchMatrixTiming.h); the board's defaults when not set.
      namespace timing = switch_matrix_timing;
      const uint32_t strobe = switchMatrix["strobeTime"]
                                  ? switchMatrix["strobeTime"].as<uint32_t>()
                                  : timing::kDefaultStrobeUs;
      if (!timing::validStrobe(strobe)) {
        ThrowHardwareError(switchMatrix["strobeTime"], "switchMatrix.strobeTime",
                           "a column is strobed " +
                               std::to_string(timing::kMinStrobeUs) + " to " +
                               std::to_string(timing::kMaxStrobeUs) +
                               " microseconds, not " + std::to_string(strobe));
      }
      if (switchMatrix["readDelay"] &&
          !timing::validReadDelay(switchMatrix["readDelay"].as<uint32_t>(),
                                  strobe)) {
        ThrowHardwareError(
            switchMatrix["readDelay"], "switchMatrix.readDelay",
            "the rows are read " + std::to_string(timing::kMinReadDelayUs) +
                " microseconds into the strobe at the earliest and by three "
                "quarters of it (" +
                std::to_string(strobe * 3 / 4) + ") at the latest, not " +
                std::to_string(switchMatrix["readDelay"].as<uint32_t>()));
      }
    } else {
      ThrowHardwareError(switchMatrix, "switchMatrix",
                         label + " cannot scan a switch matrix");
    }

    size_t index = 0;
    for (YAML::Node item : switchMatrix["switches"]) {
      const std::string path =
          "switchMatrix.switches[" + std::to_string(index++) + "]";
      if (item["port"].as<uint32_t>() >= positions) {
        ThrowHardwareError(item, path,
                           "position " +
                               std::to_string(item["port"].as<uint32_t>()) +
                               " is outside the matrix; " + label + " has " +
                               std::to_string(positions) + " with " +
                               std::to_string(rows) + " rows");
      }
    }
  }

  // --- Dedicated switches -------------------------------------------------
  size_t index = 0;
  for (YAML::Node item : config["switches"]) {
    const std::string path = "switches[" + std::to_string(index++) + "]";
    const uint8_t board = item["board"].as<uint8_t>();
    const uint32_t port = item["port"].as<uint32_t>();
    const ppuc::board::Profile profile = profileOf(board);
    const std::string label = BoardLabel(board, profile.type);
    if (port > 31 || !profile.allowsSwitch(static_cast<uint8_t>(port))) {
      ThrowHardwareError(item, path,
                         "port " + std::to_string(port) +
                             " is not a switch input on " + label);
    }
    if (strobedMatrixInUse && board == strobedMatrixBoard) {
      ThrowHardwareError(item, path,
                         "every input of " + label +
                             " is a return of its switch matrix");
    }
  }

  // --- Lamp matrix --------------------------------------------------------
  // GPIOs the matrix lamps use per board, to keep single-output lamps off
  // them: a line of the matrix switches with the strobe.
  uint32_t lampMatrixLines = 0;
  uint8_t lampMatrixBoard = 0;
  bool haveLampMatrix = false;
  const YAML::Node lampMatrix = config["lampMatrix"];
  if (lampMatrix) {
    const uint8_t board = lampMatrix["board"].as<uint8_t>();
    const ppuc::board::Profile profile = profileOf(board);
    const std::string label = BoardLabel(board, profile.type);
    const uint8_t rows = lampMatrix["rows"].as<uint8_t>();
    if (!profile.has(ppuc::board::kCapLampMatrix)) {
      ThrowHardwareError(lampMatrix, "lampMatrix",
                         label + " cannot drive a lamp matrix");
    }
    if (rows == 0 || rows > profile.lampMatrix.rows) {
      ThrowHardwareError(lampMatrix, "lampMatrix",
                         label + " supports 1 to " +
                             std::to_string(profile.lampMatrix.rows) +
                             " rows");
    }
    haveLampMatrix = true;
    lampMatrixBoard = board;
    const uint32_t positions =
        static_cast<uint32_t>(profile.lampMatrix.columns) * rows;
    size_t lampIndex = 0;
    for (YAML::Node item : lampMatrix["lamps"]) {
      const std::string path =
          "lampMatrix.lamps[" + std::to_string(lampIndex++) + "]";
      const uint32_t position = item["port"].as<uint32_t>();
      if (position >= positions) {
        ThrowHardwareError(item, path,
                           "position " + std::to_string(position) +
                               " is outside the matrix; " + label + " has " +
                               std::to_string(positions) + " with " +
                               std::to_string(rows) + " rows");
      }
      if (item["number"].as<uint32_t>() == 0 && !HasLampZero(config)) {
        ThrowHardwareError(item, path, "lamp number 0 is not a lamp");
      }
      lampMatrixLines |=
          ppuc::board::pinBit(profile.lampMatrix.columnPins[position / rows]) |
          ppuc::board::pinBit(profile.lampMatrix.rowPins[position % rows]);
    }
  }

  // --- PWM outputs --------------------------------------------------------
  std::unordered_map<uint8_t, std::vector<uint8_t>> pwmPortsByBoard;
  index = 0;
  for (YAML::Node item : config["pwmOutput"]) {
    const std::string path = "pwmOutput[" + std::to_string(index++) + "]";
    const uint8_t board = item["board"].as<uint8_t>();
    const uint32_t port = item["port"].as<uint32_t>();
    const std::string type = item["type"].as<std::string>();
    const ppuc::board::Profile profile = profileOf(board);
    const std::string label = BoardLabel(board, profile.type);
    if (type == "gi") {
      const uint32_t string = item["number"].as<uint32_t>();
      if (string < 1 || string > ppuc::v2::kGiStrings) {
        ThrowHardwareError(item, path,
                           "GI string " + std::to_string(string) +
                               " does not exist; they are 1 to " +
                               std::to_string(ppuc::v2::kGiStrings));
      }
    }
    const uint8_t pin = port > 31 ? 0xFF : static_cast<uint8_t>(port);

    if (profile.has(ppuc::board::kCapLampMatrix)) {
      // Lamp drivers with no PWM behind them: a lamp wired to one output is
      // fine, anything else is not.
      if (type != "lamp" && type != "gi") {
        ThrowHardwareError(item, path,
                           label + " drives lamps only, not a " + type);
      }
      if (!profile.allowsDirectLamp(pin)) {
        ThrowHardwareError(item, path,
                           "port " + std::to_string(port) +
                               " is not an output on " + label);
      }
      if (haveLampMatrix && board == lampMatrixBoard &&
          (lampMatrixLines & ppuc::board::pinBit(pin)) != 0) {
        ThrowHardwareError(item, path,
                           "port " + std::to_string(port) +
                               " is a line of the lamp matrix on " + label);
      }
      continue;
    }

    if (!profile.allowsPwm(pin)) {
      ThrowHardwareError(item, path,
                         "port " + std::to_string(port) +
                             " is not an output on " + label);
    }
    if (strobedMatrixInUse && board == strobedMatrixBoard &&
        profile.isStrobePin(pin)) {
      ThrowHardwareError(item, path,
                         "port " + std::to_string(port) +
                             " is a strobe of the switch matrix on " + label);
    }
    for (uint8_t other : pwmPortsByBoard[board]) {
      // Two GPIOs sixteen apart are one PWM channel on the RP2040: whatever
      // is written to one comes out of both.
      if (ppuc::board::sharesPwmChannel(pin, other)) {
        ThrowHardwareError(item, path,
                           "port " + std::to_string(port) + " shares its PWM "
                           "channel with port " + std::to_string(other) +
                               " on " + label +
                               "; driving one would drive the other");
      }
    }
    pwmPortsByBoard[board].push_back(pin);
  }

  // --- LED strings --------------------------------------------------------
  index = 0;
  for (YAML::Node item : config["ledStripes"]) {
    const std::string path = "ledStripes[" + std::to_string(index++) + "]";
    const uint8_t board = item["board"].as<uint8_t>();
    const uint32_t port = item["port"].as<uint32_t>();
    const ppuc::board::Profile profile = profileOf(board);
    if (port > 31 || !profile.allowsLedString(static_cast<uint8_t>(port))) {
      ThrowHardwareError(item, path,
                         "port " + std::to_string(port) +
                             " is not the LED output of " +
                             BoardLabel(board, profile.type));
    }
  }
}

// Whether an output follows a GI string, its number, instead of a lamp or a
// coil.
bool IsGiOutput(const YAML::Node& output) {
  return output["type"].as<std::string>() == "gi";
}

// The lamps on the bus that are libppuc's own, numbered from 65535 down.
struct OwnLamps {
  // The LEDs with mixColors; those that mix the same three share one.
  std::map<ppuc::LampMixer::Lamps, uint16_t> numbers;
  // The outputs that follow a GI string, by board and port. To a board they
  // are lamps, so it needs no firmware for them. A board switches one output
  // of a number only (io-boards findRegisteredOutput), so the outputs of a
  // string have a number each there; the next board uses the same ones again.
  struct GiOutput {
    uint8_t string;
    uint16_t number;
  };
  std::map<std::pair<uint32_t, uint32_t>, GiOutput> gi;
  // Those of their lamps that start an effect on a board. The boards have to
  // know them; the others stay off the bus.
  std::set<uint16_t> triggers;

  static ppuc::LampMixer::Lamps LampsOf(const YAML::Node& led) {
    const RgbLamps lamps = ReadRgbLamps(led);
    return {static_cast<uint16_t>(lamps.red),
            static_cast<uint16_t>(lamps.green),
            static_cast<uint16_t>(lamps.blue)};
  }
  uint16_t NumberOf(const YAML::Node& led) const {
    return numbers.at(LampsOf(led));
  }
  static std::pair<uint32_t, uint32_t> PlaceOf(const YAML::Node& output) {
    return {output["board"].as<uint32_t>(), output["port"].as<uint32_t>()};
  }
  uint16_t NumberOfGi(const YAML::Node& output) const {
    return gi.at(PlaceOf(output)).number;
  }
};

OwnLamps PlanOwnLamps(const YAML::Node& config) {
  OwnLamps mixed;
  std::set<uint32_t> used;
  std::set<uint16_t> triggers;
  const auto effects = [&triggers](const YAML::Node& item) {
    if (!HasSequenceItems(item["effects"])) {
      return;
    }
    for (const YAML::Node& effect : item["effects"]) {
      const YAML::Node trigger = effect["simpleTrigger"];
      if (trigger && trigger["source"].as<std::string>() != "switch") {
        triggers.insert(
            static_cast<uint16_t>(trigger["number"].as<uint32_t>()));
      }
    }
  };
  if (HasSequenceItems(config["pwmOutput"])) {
    for (const YAML::Node& output : config["pwmOutput"]) {
      if (IsGiOutput(output)) {
        mixed.gi.insert_or_assign(
            OwnLamps::PlaceOf(output),
            OwnLamps::GiOutput{output["number"].as<uint8_t>(), 0});
      } else {
        used.insert(output["number"].as<uint32_t>());
      }
      effects(output);
    }
  }
  if (config["lampMatrix"] && HasSequenceItems(config["lampMatrix"]["lamps"])) {
    for (const YAML::Node& lamp : config["lampMatrix"]["lamps"]) {
      used.insert(lamp["number"].as<uint32_t>());
    }
  }
  if (HasSequenceItems(config["ledStripes"])) {
    for (const YAML::Node& stripe : config["ledStripes"]) {
      effects(stripe);
      if (!HasSequenceItems(stripe["lamps"])) {
        continue;
      }
      for (const YAML::Node& led : stripe["lamps"]) {
        if (FollowsThreeLamps(led)) {
          const RgbLamps lamps = ReadRgbLamps(led);
          used.insert({lamps.red, lamps.green, lamps.blue});
          if (MixesColors(led)) {
            mixed.numbers.emplace(OwnLamps::LampsOf(led), 0);
          }
        } else {
          used.insert(led["number"].as<uint32_t>());
        }
      }
    }
  }
  used.insert(triggers.begin(), triggers.end());
  uint32_t next = 0xFFFF;
  const auto take = [&] {
    while (used.count(next) != 0) {
      --next;
    }
    return static_cast<uint16_t>(next--);
  };
  // A string's first, second, ... output on any board.
  std::map<std::pair<uint8_t, size_t>, uint16_t> giNumbers;
  std::map<std::pair<uint32_t, uint8_t>, size_t> giCounts;
  for (auto& [place, output] : mixed.gi) {
    const size_t nth = giCounts[{place.first, output.string}]++;
    const auto [it, added] = giNumbers.try_emplace({output.string, nth}, 0);
    if (added) {
      it->second = take();
    }
    output.number = it->second;
  }
  for (auto& [lamps, number] : mixed.numbers) {
    number = take();
    for (const uint16_t lamp : lamps) {
      if (triggers.count(lamp) != 0) {
        mixed.triggers.insert(lamp);
      }
    }
  }
  return mixed;
}

// The lamps of a game, all boards included, and their numbers on the bus.
// Throws when there are more than the output frame has room for.
ppuc::LampNumbers AssignLampNumbers(const YAML::Node& config) {
  std::set<uint16_t> strings;
  std::set<uint16_t> drivers;
  const auto add = [](std::set<uint16_t>& lamps, const YAML::Node& item,
                      const char* field) {
    const uint32_t number = item[field].as<uint32_t>();
    if (number > 0xFFFF) {
      throw std::runtime_error("invalid YAML configuration: lamp number " +
                               std::to_string(number) + " is above 65535 at " +
                               FormatYamlLocation(item[field].Mark()));
    }
    lamps.insert(static_cast<uint16_t>(number));
  };
  if (HasSequenceItems(config["ledStripes"])) {
    const OwnLamps mixed = PlanOwnLamps(config);
    strings.insert(mixed.triggers.begin(), mixed.triggers.end());
    for (const YAML::Node& stripe : config["ledStripes"]) {
      if (!HasSequenceItems(stripe["lamps"])) {
        continue;
      }
      for (const YAML::Node& led : stripe["lamps"]) {
        if (FollowsThreeLamps(led)) {
          std::set<uint16_t> own;
          for (const char* channel : {"red", "green", "blue"}) {
            add(own, led, channel);
          }
          if (MixesColors(led)) {
            strings.insert(mixed.NumberOf(led));
          } else {
            strings.insert(own.begin(), own.end());
          }
        } else {
          add(strings, led, "number");
        }
      }
    }
  }
  if (config["lampMatrix"] && HasSequenceItems(config["lampMatrix"]["lamps"])) {
    for (const YAML::Node& lamp : config["lampMatrix"]["lamps"]) {
      add(drivers, lamp, "number");
    }
  }
  if (HasSequenceItems(config["pwmOutput"])) {
    for (const YAML::Node& output : config["pwmOutput"]) {
      if (output["type"].as<std::string>() == "lamp") {
        add(drivers, output, "number");
      }
    }
    for (const auto& [place, output] : PlanOwnLamps(config).gi) {
      drivers.insert(output.number);
    }
  }

  ppuc::LampNumbers numbers;
  if (!numbers.Assign(strings, drivers, HasLampZero(config))) {
    std::set<uint16_t> all = strings;
    all.insert(drivers.begin(), drivers.end());
    throw std::runtime_error(
        "invalid YAML configuration: the game uses " +
        std::to_string(all.size()) + " lamps, the bus has room for " +
        std::to_string(ppuc::LampNumbers::kMaxLamps) +
        (all.size() > ppuc::LampNumbers::kMaxLamps
             ? std::string()
             : std::string(", and the last free number is not for a lamp "
                           "matrix or an output")));
  }
  return numbers;
}

// PinMAME's cabinet switch numbers, 0 and below, to the bus's
// (SwitchNumbers.h). `zeroIsNone`: where a switch is named rather than
// declared, 0 says that there is none and stays.
void FoldSwitchNumber(YAML::Node node, bool zeroIsNone) {
  if (!node || !node.IsScalar()) {
    return;
  }
  int number = 0;
  if (!YAML::convert<int>::decode(node, number) ||
      !ppuc::IsPinmameCabinetSwitch(number) || (number == 0 && zeroIsNone)) {
    return;  // the validation reports what is no number
  }
  node = std::to_string(ppuc::FromPinmameSwitch(number));
}

void FoldSwitchNumbers(const YAML::Node& config) {
  if (!config.IsMap()) {
    return;
  }
  const auto each = [](const YAML::Node& list, const auto& visit) {
    if (HasSequenceItems(list)) {
      for (YAML::Node item : list) {
        visit(item);
      }
    }
  };
  const auto declared = [](const YAML::Node& item) {
    if (item.IsMap()) {
      FoldSwitchNumber(item["number"], false);
    }
  };
  const auto named = [](const YAML::Node& item) {
    FoldSwitchNumber(item, true);
  };
  const auto effects = [&](const YAML::Node& item) {
    if (!item.IsMap()) {
      return;
    }
    each(item["effects"], [&](const YAML::Node& effect) {
      if (!effect.IsMap() || !effect["simpleTrigger"] ||
          !effect["simpleTrigger"].IsMap()) {
        return;
      }
      const YAML::Node trigger = effect["simpleTrigger"];
      if (OptionalStringField(trigger, "source") == "switch") {
        named(trigger["number"]);
      }
    });
  };

  each(config["switches"], declared);
  if (config["switchMatrix"] && config["switchMatrix"].IsMap()) {
    each(config["switchMatrix"]["switches"], declared);
  }
  named(config["coinDoorClosedSwitch"]);
  each(config["pwmOutput"], [&](const YAML::Node& output) {
    if (output.IsMap()) {
      named(output["fastFlipSwitch"]);
      each(output["stopSwitches"], named);
      effects(output);
    }
  });
  each(config["ledStripes"], effects);
  each(config["cpuLedStripes"], effects);
  if (config["switchGroups"] && config["switchGroups"].IsMap()) {
    for (const auto& group : config["switchGroups"]) {
      if (group.second.IsMap()) {
        each(group.second["switches"], named);
      }
    }
  }
}

void ValidatePpucConfiguration(const YAML::Node& config) {
  ValidateRequiredMap(config, "root");
  ValidateRequiredField<bool>(config, "root", "debug");
  ValidateRequiredField<std::string>(config, "root", "rom");
  ValidateRequiredField<std::string>(config, "root", "serialPort");
  ValidateRequiredField<std::string>(config, "root", "platform");
  ValidateRequiredField<uint8_t>(config, "root", "coinDoorClosedSwitch");
  ValidateRequiredField<uint8_t>(config, "root", "gameOnSolenoid");
  // The board drives the flippers on its own between game start and game
  // over. See ValidateBoardFlippers.
  ValidateOptionalField<bool>(config, "root", "boardFlippers");

  const YAML::Node boards = config["boards"];
  ValidateRequiredSequence(boards, "boards");
  size_t boardIndex = 0;
  for (YAML::Node board : boards) {
    const std::string path = "boards[" + std::to_string(boardIndex++) + "]";
    ValidateRequiredMap(board, path);
    ValidateRequiredField<uint8_t>(board, path, "number");
    ValidateRequiredField<bool>(board, path, "pollEvents");
    ValidateOptionalField<bool>(board, path, "slowSwitches");
    ValidateOptionalField<bool>(board, path, "firstInChain");
    ValidateOptionalField<bool>(board, path, "virtual");
    // Which hardware this is. Optional, and IO_16_8_1 when absent: that is
    // what every board was before the others existed.
    ValidateOptionalField<std::string>(board, path, "type");
  }

  const YAML::Node switchMatrix = config["switchMatrix"];
  if (switchMatrix) {
    ValidateRequiredMap(switchMatrix, "switchMatrix");
    ValidateRequiredField<uint8_t>(switchMatrix, "switchMatrix", "board");
    ValidateRequiredField<bool>(switchMatrix, "switchMatrix", "activeLow");
    ValidateRequiredField<uint8_t>(switchMatrix, "switchMatrix", "rows");
    ValidateOptionalField<uint32_t>(switchMatrix, "switchMatrix", "strobeTime");
    ValidateOptionalField<uint32_t>(switchMatrix, "switchMatrix", "readDelay");
    ValidateOptionalItems(
        switchMatrix, "switches", "switchMatrix",
        [](const YAML::Node& item, const std::string& itemPath) {
          ValidateRequiredField<std::string>(item, itemPath, "description");
          ValidateRequiredField<uint8_t>(item, itemPath, "board");
          ValidateRequiredField<uint32_t>(item, itemPath, "port");
          ValidateRequiredField<uint32_t>(item, itemPath, "number");
          ValidateOptionalField<bool>(item, itemPath, "button");
        });
  }

  // A strobed lamp matrix: high-side columns by low-side rows. `port` is the
  // zero-based position column * rows + row, as in switchMatrix.
  const YAML::Node lampMatrix = config["lampMatrix"];
  if (lampMatrix) {
    ValidateRequiredMap(lampMatrix, "lampMatrix");
    ValidateRequiredField<uint8_t>(lampMatrix, "lampMatrix", "board");
    ValidateRequiredField<uint8_t>(lampMatrix, "lampMatrix", "rows");
    ValidateOptionalItems(
        lampMatrix, "lamps", "lampMatrix",
        [](const YAML::Node& item, const std::string& itemPath) {
          ValidateRequiredField<std::string>(item, itemPath, "description");
          ValidateRequiredField<uint8_t>(item, itemPath, "port");
          ValidateRequiredField<uint16_t>(item, itemPath, "number");
        });
  }

  ValidateOptionalItems(config, "switches", "root",
                        [](const YAML::Node& item,
                           const std::string& itemPath) {
                          ValidateRequiredField<std::string>(
                              item, itemPath, "description");
                          ValidateRequiredField<uint8_t>(
                              item, itemPath, "board");
                          ValidateRequiredField<uint32_t>(
                              item, itemPath, "port");
                          ValidateRequiredField<uint32_t>(
                              item, itemPath, "number");
                          ValidateRequiredField<uint32_t>(
                              item, itemPath, "debounce");
                          ValidateOptionalField<std::string>(
                              item, itemPath, "debounceMode");
                          ValidateOptionalField<std::string>(
                              item, itemPath, "debounce_mode");
                          ValidateOptionalField<bool>(
                              item, itemPath, "button");
                        });

  const YAML::Node switchGroups = config["switchGroups"];
  if (switchGroups) {
    if (!switchGroups.IsMap()) {
      throw std::runtime_error("invalid YAML configuration: 'switchGroups' "
                               "must be a map at " +
                               FormatYamlLocation(switchGroups.Mark()));
    }

    for (YAML::const_iterator it = switchGroups.begin();
         it != switchGroups.end(); ++it) {
      const std::string name = it->first.as<std::string>();
      if (name.empty()) {
        throw std::runtime_error(
            "invalid YAML configuration: switchGroups contains an empty group "
            "name at " +
            FormatYamlLocation(it->first.Mark()));
      }
      if (name == "buttons") {
        throw std::runtime_error(
            "invalid YAML configuration: switchGroups.buttons is reserved for "
            "switches with button: true");
      }

      const YAML::Node group = it->second;
      const std::string groupPath = "switchGroups." + name;
      ValidateRequiredMap(group, groupPath);
      ValidateRequiredSequence(group["switches"], groupPath + ".switches");
      size_t switchIndex = 0;
      for (YAML::Node switchNumber : group["switches"]) {
        try {
          switchNumber.as<uint16_t>();
        } catch (const YAML::Exception& e) {
          throw std::runtime_error(
              "invalid YAML configuration: " + groupPath + ".switches[" +
              std::to_string(switchIndex) + "] at " +
              FormatYamlLocation(switchNumber.Mark()) + ": " + e.what());
        }
        ++switchIndex;
      }
    }
  }

  ValidateOptionalItems(config, "coilGiMappings", "root",
                        [](const YAML::Node& item,
                           const std::string& itemPath) {
                          ValidateRequiredField<uint32_t>(
                              item, itemPath, "coil");
                          ValidateRequiredField<uint32_t>(
                              item, itemPath, "gi");
                          ValidateOptionalField<uint32_t>(
                              item, itemPath, "onBrightness");
                          ValidateOptionalField<uint32_t>(
                              item, itemPath, "offBrightness");
                        });

  ValidateOptionalItems(config, "pwmOutput", "root",
                        [](const YAML::Node& item,
                           const std::string& itemPath) {
                          ValidateRequiredField<std::string>(
                              item, itemPath, "description");
                          ValidateRequiredField<uint8_t>(
                              item, itemPath, "board");
                          ValidateRequiredField<uint32_t>(
                              item, itemPath, "port");
                          ValidateRequiredField<uint32_t>(
                              item, itemPath, "number");
                          ValidateRequiredField<uint32_t>(
                              item, itemPath, "power");
                          ValidateRequiredField<uint32_t>(
                              item, itemPath, "minPulseTime");
                          ValidateRequiredField<uint32_t>(
                              item, itemPath, "maxPulseTime");
                          ValidateRequiredField<uint32_t>(
                              item, itemPath, "holdPower");
                          ValidateRequiredField<uint32_t>(
                              item, itemPath, "holdPowerActivationTime");
                          ValidateRequiredField<uint32_t>(
                              item, itemPath, "fastFlipSwitch");
                          ValidateRequiredField<std::string>(
                              item, itemPath, "type");
                          ValidateOptionalField<bool>(
                              item, itemPath, "ballSearch");
                          // Declares a coil that carries its own hold winding,
                          // so an unbounded pulse on the power winding is not
                          // the fire risk it would otherwise be. See
                          // WarnAboutUnprotectedSolenoids below.
                          ValidateOptionalField<bool>(
                              item, itemPath, "dualWinding");
                          // eosSwitch was metadata only and never reached a
                          // board; the EOS that cuts a power winding is a stop
                          // switch. See ValidateEosFields.
                          ValidateEosFields(item, itemPath);
                          // Declares a coil that is the hold winding of a pair
                          // driven separately - WPC Fliptronic flippers, where
                          // the CPU drives power and hold as two outputs. A
                          // hold winding is built to sit energised, so it needs
                          // no bound. See WarnAboutUnprotectedSolenoids below.
                          ValidateOptionalField<bool>(
                              item, itemPath, "holdWinding");
                          // Driven by the ROM with no game running, such as
                          // Dirty Harry's gun search at boot. The board's
                          // game-on gate does not apply to it; the coin door
                          // still does.
                          ValidateOptionalField<bool>(
                              item, itemPath, "ignoreGameOn");
                          ValidateRomSpeed(item, itemPath);
                          // Switches that cut this output the moment they
                          // close: a flipper's EOS, or the switch at each end
                          // of a motor's travel. The opposite polarity to
                          // fastFlipSwitch, which runs an output while closed.
                          ValidateStopSwitches(item, itemPath);
                          ValidateCoolDown(item, itemPath);
                          ValidateOptionalItems(
                              item, "effects", itemPath,
                              [](const YAML::Node& effect,
                                 const std::string& effectPath) {
                                ValidateRequiredField<uint32_t>(
                                    effect, effectPath, "duration");
                                ValidateEffectModeField(
                                    effect, effectPath, "effect");
                                ValidateRequiredField<uint32_t>(
                                    effect, effectPath, "frequency");
                                ValidateRequiredField<uint32_t>(
                                    effect, effectPath, "maxIntensity");
                                ValidateRequiredField<uint32_t>(
                                    effect, effectPath, "minIntensity");
                                ValidateRequiredField<uint32_t>(
                                    effect, effectPath, "mode");
                                ValidateRequiredField<uint32_t>(
                                    effect, effectPath, "priority");
                                ValidateRequiredField<int16_t>(
                                    effect, effectPath, "repeat");
                                ValidateNamedEffectTriggerFields(
                                    effect, effectPath);
                              });
                        });

  ValidateOptionalItems(config, "ledStripes", "root",
                        [](const YAML::Node& item,
                           const std::string& itemPath) {
                          ValidateRequiredField<uint8_t>(
                              item, itemPath, "board");
                          ValidateRequiredField<uint32_t>(
                              item, itemPath, "port");
                          ValidateRequiredField<std::string>(
                              item, itemPath, "ledType");
                          const std::string ledType =
                              item["ledType"].as<std::string>();
                          if (ResolveLedTypeValue(ledType) == 0) {
                            throw std::runtime_error(
                                "invalid YAML configuration: " + itemPath +
                                ".ledType has unsupported value '" + ledType +
                                "' at " +
                                FormatYamlLocation(item["ledType"].Mark()));
                          }
                          ValidateRequiredField<uint32_t>(
                              item, itemPath, "brightness");
                          ValidateRequiredField<uint32_t>(
                              item, itemPath, "amount");
                          ValidateRequiredField<uint32_t>(
                              item, itemPath, "afterGlow");
                          ValidateRequiredField<uint32_t>(
                              item, itemPath, "lightUp");

                          ValidateLedSegmentsAndEffects(item, itemPath);

                          ValidateLedConfigBlock(item, "flashers", itemPath);
                          ValidateLedConfigBlock(item, "gi", itemPath);
                          ValidateLedLamps(item, itemPath);
                        });

  ValidateCpuLedStripes(config);

  ValidateBoardHardware(config);

  AssignLampNumbers(config);
}

std::unordered_map<std::string, std::vector<uint16_t>> ParseSwitchGroups(
    const YAML::Node& config) {
  std::unordered_map<std::string, std::vector<uint16_t>> groups;

  auto addButtonSwitches = [&groups](const YAML::Node& switches) {
    if (!HasSequenceItems(switches)) {
      return;
    }
    for (YAML::Node n_switch : switches) {
      if (n_switch["button"] && n_switch["button"].as<bool>()) {
        groups["buttons"].push_back(n_switch["number"].as<uint16_t>());
      }
    }
  };

  const YAML::Node switchMatrix = config["switchMatrix"];
  if (switchMatrix) {
    addButtonSwitches(switchMatrix["switches"]);
  }
  addButtonSwitches(config["switches"]);

  const YAML::Node switchGroups = config["switchGroups"];
  if (switchGroups) {
    for (YAML::const_iterator it = switchGroups.begin();
         it != switchGroups.end(); ++it) {
      const std::string name = it->first.as<std::string>();
      std::vector<uint16_t> numbers;
      for (YAML::Node switchNumber : it->second["switches"]) {
        numbers.push_back(switchNumber.as<uint16_t>());
      }
      groups[name] = std::move(numbers);
    }
  }

  for (auto& entry : groups) {
    auto& numbers = entry.second;
    std::sort(numbers.begin(), numbers.end());
    numbers.erase(std::unique(numbers.begin(), numbers.end()), numbers.end());
  }

  return groups;
}

std::vector<PPUCCoilGiMapping> ParseCoilGiMappings(const YAML::Node& config) {
  std::vector<PPUCCoilGiMapping> mappings;
  const YAML::Node coilGiMappings = config["coilGiMappings"];
  if (!HasSequenceItems(coilGiMappings)) {
    return mappings;
  }

  for (YAML::Node item : coilGiMappings) {
    PPUCCoilGiMapping mapping;
    mapping.coil = item["coil"].as<uint16_t>();
    mapping.gi = item["gi"].as<uint8_t>();
    mapping.onBrightness =
        item["onBrightness"] ? item["onBrightness"].as<uint8_t>() : 8;
    mapping.offBrightness =
        item["offBrightness"] ? item["offBrightness"].as<uint8_t>() : 0;
    mappings.push_back(mapping);
  }

  return mappings;
}

}  // namespace

PPUC::PPUC() {
  m_pRS485Comm = new RS485Comm();
  m_pCpuLeds = new ppuc::CpuLeds();
  m_pLampMixer = new ppuc::LampMixer();
  m_pRS485Comm->SetSwitchObserver([this](uint16_t number, uint8_t state) {
    m_pCpuLeds->HandleEvent(EVENT_SOURCE_SWITCH, number, state);
  });
}

PPUC::~PPUC() {
  m_pRS485Comm->Disconnect();
  delete m_pRS485Comm;
  delete m_pCpuLeds;
  delete m_pLampMixer;
}

void PPUC::SetLogMessageCallback(PPUC_LogMessageCallback callback,
                                 const void* userData) {
  m_pRS485Comm->SetLogMessageCallback(callback, userData);
}

void PPUC::Disconnect() { m_pRS485Comm->Disconnect(); }

bool PPUC::OpenBus() {
  if (!m_pRS485Comm->Connect(m_serial.c_str())) {
    return false;
  }
  m_pRS485Comm->SetRuntimeEnabled(false);
  return true;
}

void PPUC::CloseBus() { m_pRS485Comm->Disconnect(); }

std::vector<PPUCBoardVersion> PPUC::ScanBoards(uint32_t timeoutMs) {
  m_pRS485Comm->SettleBusBeforeAdmin();
  std::vector<PPUCBoardVersion> versions;
  for (uint8_t board = 0; board < ppuc::v2::kMaxBoards; ++board) {
    versions.push_back(m_pRS485Comm->QueryBoardVersion(board, timeoutMs));
  }
  return versions;
}

PPUCBoardVersion PPUC::QueryBoardVersionAt(uint8_t board, uint32_t timeoutMs) {
  return m_pRS485Comm->QueryBoardVersion(board, timeoutMs);
}

PPUCBoardStats PPUC::QueryBoardStatsAt(uint8_t board, uint32_t timeoutMs) {
  return m_pRS485Comm->QueryBoardStats(board, timeoutMs);
}

PPUCBoardDiagnostics PPUC::QueryBoardDiagnosticsAt(uint8_t board,
                                                   uint32_t timeoutMs) {
  return m_pRS485Comm->QueryBoardDiagnostics(board, timeoutMs);
}

uint8_t PPUC::ResolveLedType(const std::string& type) {
  return ResolveLedTypeValue(type);
}

namespace {
// Defined below, next to ResolvePwmType which it depends on.
void WarnAboutUnprotectedSolenoids(const YAML::Node& config);
bool BoardFlippersRequested(const YAML::Node& config);
std::set<uint32_t> FlipperButtons(const YAML::Node& config);
bool IsBoardFlipperOutput(const YAML::Node& item,
                          const std::set<uint32_t>& buttons);
void ValidateBoardFlippers(const YAML::Node& config);
void WarnAboutKicksWithoutLength(const YAML::Node& config);
}  // namespace
uint32_t ResolveSimpleTriggerSource(const std::string& source);

void PPUC::LoadConfiguration(const char* configFile) {
  // Load config file. But options set via command line are preferred.
  try {
    m_ppucConfig = YAML::LoadFile(configFile);
    FoldSwitchNumbers(m_ppucConfig);
    ValidatePpucConfiguration(m_ppucConfig);
    WarnAboutUnprotectedSolenoids(m_ppucConfig);
    ValidateBoardFlippers(m_ppucConfig);
    WarnAboutKicksWithoutLength(m_ppucConfig);
    m_switchGroups = ParseSwitchGroups(m_ppucConfig);
    m_coilGiMappings = ParseCoilGiMappings(m_ppucConfig);
  } catch (const YAML::Exception& e) {
    throw std::runtime_error(
        "invalid YAML configuration in '" + std::string(configFile) + "' at " +
        FormatYamlLocation(e.mark) + ": " + e.what());
  }

  const std::string rootContext =
      ConfigItemContext(m_ppucConfig, "root");
  m_debug = ReadRequiredYamlField<bool>(m_ppucConfig, "debug", rootContext);
  std::string c_rom =
      ReadRequiredYamlField<std::string>(m_ppucConfig, "rom", rootContext);
  m_rom = c_rom;
  std::string c_serial = ReadRequiredYamlField<std::string>(
      m_ppucConfig, "serialPort", rootContext);
  m_serial = c_serial;
  std::string c_platform = ReadRequiredYamlField<std::string>(
      m_ppucConfig, "platform", rootContext);
  m_platform = ppuc::PlatformFromName(c_platform);

  for (auto& colors : m_configuredGiColors) {
    colors.clear();
  }
  m_configuredLampColors.clear();
  m_rgbLampBoards.clear();
  {
    std::lock_guard<std::mutex> lock(m_lampMixerMutex);
    m_pLampMixer->Clear();
    const OwnLamps own = PlanOwnLamps(m_ppucConfig);
    for (const auto& [lamps, number] : own.numbers) {
      m_pLampMixer->Add(number, lamps);
    }
    m_giOutputLamps.fill({});
    for (const auto& [place, output] : own.gi) {
      if (output.string >= 1 && output.string <= m_giOutputLamps.size()) {
        m_giOutputLamps[output.string - 1].insert(output.number);
      }
    }
  }
  if (HasSequenceItems(m_ppucConfig["ledStripes"])) {
    for (const YAML::Node& stripe : m_ppucConfig["ledStripes"]) {
      if (HasSequenceItems(stripe["gi"])) {
        for (const YAML::Node& led : stripe["gi"]) {
          const uint32_t number = led["number"].as<uint32_t>();
          if (number >= 1 && number <= ppuc::v2::kGiStrings) {
            m_configuredGiColors[number - 1].insert(
                ParseRequiredHexColorField(
                    led, "color", ConfigItemContext(led, "ledStripes.gi")) &
                0xFFFFFF);
          }
        }
      }
      // The lamps an RGB insert's color can be set for (SetLampColor).
      if (HasSequenceItems(stripe["lamps"])) {
        for (const YAML::Node& led : stripe["lamps"]) {
          if (MixesColors(led)) {
            continue;
          }
          if (FollowsThreeLamps(led)) {
            m_rgbLampBoards.insert(stripe["board"].as<uint8_t>());
            continue;
          }
          const uint32_t number = led["number"].as<uint32_t>();
          if (number >= 1 && number <= 0xFFFF) {
            m_configuredLampColors[static_cast<uint16_t>(number)].insert(
                ParseRequiredHexColorField(
                    led, "color", ConfigItemContext(led, "ledStripes.lamps")) &
                0xFFFFFF);
          }
        }
      }
    }
  }

  m_pRS485Comm->SetLampNumbers(AssignLampNumbers(m_ppucConfig));

  m_boardFlipperCoils.clear();
  if (BoardFlippersRequested(m_ppucConfig)) {
    const std::set<uint32_t> buttons = FlipperButtons(m_ppucConfig);
    for (const YAML::Node& item : m_ppucConfig["pwmOutput"]) {
      if (IsBoardFlipperOutput(item, buttons)) {
        m_boardFlipperCoils.push_back(item["number"].as<uint16_t>());
      }
    }
  }

  m_fastFlipCoilBoards.clear();
  if (HasSequenceItems(m_ppucConfig["pwmOutput"])) {
    for (const YAML::Node& item : m_ppucConfig["pwmOutput"]) {
      if (item["fastFlipSwitch"].as<uint32_t>() != 0) {
        m_fastFlipCoilBoards[item["number"].as<uint16_t>()] =
            item["board"].as<uint8_t>();
      }
    }
  }

  ConfigureCpuLeds();
}

void PPUC::ConfigureCpuLeds() {
  m_cpuLedStrips.clear();
  ppuc::LedEffectScheduler scheduler;
  const YAML::Node& stripes = m_ppucConfig["cpuLedStripes"];
  if (HasSequenceItems(stripes)) {
    for (const YAML::Node& stripe : stripes) {
      PPUCCpuLedStrip strip;
      strip.channel = static_cast<uint8_t>(stripe["port"].as<uint32_t>() -
                                           kFirstCpuLedPort);
      strip.ledType = ResolveLedTypeValue(stripe["ledType"].as<std::string>());
      strip.brightness =
          static_cast<uint8_t>(stripe["brightness"].as<uint32_t>());
      strip.amount = static_cast<uint16_t>(stripe["amount"].as<uint32_t>());
      std::map<uint32_t, uint8_t> segmentPositions;
      if (HasSequenceItems(stripe["segments"])) {
        for (const YAML::Node& segment : stripe["segments"]) {
          segmentPositions[segment["number"].as<uint32_t>()] =
              static_cast<uint8_t>(strip.segments.size());
          strip.segments.push_back(
              {static_cast<uint16_t>(segment["from"].as<uint32_t>()),
               static_cast<uint16_t>(segment["to"].as<uint32_t>())});
        }
      } else {
        segmentPositions[0] = 0;
        strip.segments.push_back({0, static_cast<uint16_t>(strip.amount - 1)});
      }

      if (HasSequenceItems(stripe["effects"])) {
        for (const YAML::Node& node : stripe["effects"]) {
          const std::string context =
              ConfigItemContext(node, "cpuLedStripes.effects");
          ppuc::LedEffectScheduler::Effect effect;
          effect.shown.channel = strip.channel;
          effect.shown.segment =
              segmentPositions[node["segment"].as<uint32_t>()];
          effect.shown.mode =
              static_cast<uint8_t>(ResolveLedEffectMode(node["effect"]));
          effect.shown.speed =
              static_cast<uint16_t>(node["speed"].as<uint32_t>());
          effect.shown.options =
              static_cast<uint8_t>(BuildWs2812FxOptions(node));
          const std::array<uint32_t, 3> colors =
              BuildLedEffectColors(node, context);
          std::copy(colors.begin(), colors.end(), effect.shown.colors);
          effect.durationMs = node["duration"].as<uint32_t>();
          effect.priority = static_cast<int>(node["priority"].as<uint32_t>());
          effect.mode = static_cast<int>(node["mode"].as<uint32_t>());
          // On the way to a board -1 and -2 are 255 and 254, so these numbers
          // mean the same.
          const int repeat = node["repeat"].as<int16_t>();
          effect.repeat = repeat == 255 ? -1 : (repeat == 254 ? -2 : repeat);
          const size_t added = scheduler.AddEffect(effect);

          // The same triggers, in the same order, as a board is sent.
          if (node["name"]) {
            const std::string name = node["name"].as<std::string>();
            if (name.find_first_not_of(" \t\r\n") != std::string::npos) {
              scheduler.AddTrigger(
                  added, EVENT_SOURCE_EFFECT, HashNamedTriggerId(name.c_str()),
                  static_cast<uint8_t>(
                      node["value"] ? node["value"].as<uint32_t>() : 1u));
            }
          }
          if (const YAML::Node trigger = node["simpleTrigger"]) {
            scheduler.AddTrigger(
                added,
                static_cast<uint8_t>(ResolveSimpleTriggerSource(
                    trigger["source"].as<std::string>())),
                static_cast<uint16_t>(trigger["number"].as<uint32_t>()),
                static_cast<uint8_t>(trigger["value"].as<uint32_t>()));
          }
        }
      }
      m_cpuLedStrips.push_back(std::move(strip));
    }
  }
  // Lamps no board has, which nobody needs to be warned about.
  std::set<uint16_t> hostLamps = scheduler.TriggerLamps();
  hostLamps.merge(GetMixedLamps());
  m_pRS485Comm->SetHostLamps(std::move(hostLamps));
  m_pCpuLeds->Configure(std::move(scheduler));
}

void PPUC::SetCpuLedEffectCallback(
    std::function<void(const PPUCCpuLedEffect&)> callback) {
  m_pCpuLeds->SetCallback(std::move(callback));
}

bool PPUC::SetFastFlipEnabled(int coil, bool enabled) {
  const auto it = m_fastFlipCoilBoards.find(static_cast<uint16_t>(coil));
  if (coil <= 0 || it == m_fastFlipCoilBoards.end()) {
    return false;
  }
  const auto firmware = m_boardFirmware.find(it->second);
  if (!enabled && firmware != m_boardFirmware.end() &&
      firmware->second < kFastFlipFirmwareOrdinal &&
      m_fastFlipRefusedLogged.insert(it->second).second) {
    printf(
        "PPUC: WARNING: board %u needs io-boards firmware 0.5.10 to switch a "
        "fast-flip off; coil %d keeps firing from its switch\n",
        (unsigned)it->second, coil);
  }
  m_pRS485Comm->SetFastFlipEnabled(static_cast<uint16_t>(coil), enabled);
  return true;
}

bool PPUC::IsFastFlipEnabled(int coil) const {
  return m_pRS485Comm->IsFastFlipEnabled(static_cast<uint16_t>(coil));
}

void PPUC::SetDebug(bool debug) {
  m_pRS485Comm->SetDebug(debug);
  m_debug = debug;
}

void PPUC::SetDebugErrors(bool debugErrors) {
  m_pRS485Comm->SetDebugErrors(debugErrors);
}

void PPUC::SetSkippedBoardsCsv(const char* skippedBoardsCsv) {
  m_skippedBoards.clear();

  if (!skippedBoardsCsv || skippedBoardsCsv[0] == '\0') {
    return;
  }

  const std::string csv(skippedBoardsCsv);
  size_t start = 0;
  while (start < csv.size()) {
    const size_t end = csv.find(',', start);
    const std::string token =
        csv.substr(start, end == std::string::npos ? std::string::npos
                                                   : end - start);
    if (!token.empty()) {
      char* parseEnd = nullptr;
      const long value = strtol(token.c_str(), &parseEnd, 10);
      if (parseEnd != token.c_str() && *parseEnd == '\0' &&
          value >= 0 && value <= 255) {
        m_skippedBoards.insert(static_cast<uint8_t>(value));
      }
    }

    if (end == std::string::npos) {
      break;
    }
    start = end + 1;
  }
}

void PPUC::SetSwitchReplyDelayUs(uint32_t delayUs) {
  m_switchReplyDelayUs = delayUs;
  m_pRS485Comm->SetSwitchReplyDelayUs(delayUs);
}

void PPUC::SetSwitchIdleRefreshPolls(uint32_t polls) {
  m_switchIdleRefreshPolls = polls > 255 ? 255 : polls;
}

void PPUC::SetCoilHoldFrames(uint8_t holdFrames) {
  m_coilHoldFrames = holdFrames;
  m_pRS485Comm->SetCoilHoldFrames(holdFrames);
}

void PPUC::SetOutputFrameIntervalMs(uint32_t intervalMs) {
  m_pRS485Comm->SetOutputFrameIntervalMs(intervalMs);
}

void PPUC::SetOutputFrameFixedRate(bool fixedRate) {
  m_pRS485Comm->SetOutputFrameFixedRate(fixedRate);
}

void PPUC::SetOutputFrameMinGapUs(uint32_t minGapUs) {
  m_pRS485Comm->SetOutputFrameMinGapUs(minGapUs);
}

void PPUC::SetDisableFastFlipForTests(bool disableFastFlipForTests) {
  m_disableFastFlipForTests = disableFastFlipForTests;
}

void PPUC::SetForceHardReset(bool forceHardReset) {
  m_forceHardReset = forceHardReset;
}

bool PPUC::GetDebug() { return m_debug; }

uint8_t PPUC::GetConfiguredBoardType(uint8_t board) {
  for (YAML::Node n_board : m_ppucConfig["boards"]) {
    if (n_board["number"] && n_board["number"].as<uint8_t>() == board) {
      return ConfiguredBoardType(n_board);
    }
  }
  return ppuc::v2::kBoardTypeUnknown;
}

void PPUC::SetRom(const char* rom) { m_rom = rom ? rom : ""; }

const char* PPUC::GetRom() { return m_rom.c_str(); }

void PPUC::SetSerial(const char* serial) { m_serial = serial ? serial : ""; }

const char* PPUC::GetSerial() { return m_serial.c_str(); }

bool PPUC::AbortConfigurationEarly() const {
  return m_pRS485Comm->ShouldAbortConfigurationEarly();
}

namespace {
uint32_t ResolvePwmType(const std::string& type) {
  if (type == "flasher") {
    return PWM_TYPE_FLASHER;
  }
  // An output that follows a GI string is a lamp to its board (OwnLamps).
  if (type == "lamp" || type == "gi") {
    return PWM_TYPE_LAMP;
  }
  if (type == "motor") {
    return PWM_TYPE_MOTOR;
  }
  if (type == "shaker") {
    return PWM_TYPE_SHAKER;
  }
  return PWM_TYPE_SOLENOID;
}

// Whether leaving this device energised indefinitely damages something.
//
// Solenoids, motors and shakers move mass and dissipate real power. Flashers
// count too: a flasher driven from a PWM output is an incandescent bulb behind
// a driver transistor, and holding it on cooks the bulb and its socket.
//
// A flasher mapped to a WS2812 needs no such protection, and is not a
// consideration here: addressable LEDs are configured as a role under
// `ledStripes`, never as a `pwmOutput` entry. Anything reaching this function
// is driven from a real PWM output.
//
// Lamps are the exception - a lamp output is meant to sit on indefinitely.
bool BoardFlippersRequested(const YAML::Node& config) {
  return config["boardFlippers"] && config["boardFlippers"].as<bool>();
}

// Whether a coil stays on for as long as its fast-flip switch is closed, by
// the rule the board uses (FastSwitchOutputHolds): an EOS, a hold power, or no
// maximum pulse time. A sling or a jet fires a bounded pulse instead.
bool HoldsWhileSwitchClosed(const YAML::Node& item) {
  if (ResolvePwmType(item["type"].as<std::string>()) != PWM_TYPE_SOLENOID) {
    return false;
  }
  if (item["fastFlipSwitch"].as<uint32_t>() == 0) {
    return false;
  }
  const std::vector<uint32_t> stops = ReadStopSwitches(item);
  return FastSwitchOutputHolds(
      static_cast<uint16_t>(item["maxPulseTime"].as<uint32_t>()),
      static_cast<uint16_t>(item["holdPowerActivationTime"].as<uint32_t>()),
      static_cast<uint8_t>(stops.size() > 0 ? stops[0] : 0),
      static_cast<uint8_t>(stops.size() > 1 ? stops[1] : 0));
}

// Flipper buttons: the fast-flip switches that hold at least one coil on.
std::set<uint32_t> FlipperButtons(const YAML::Node& config) {
  std::set<uint32_t> buttons;
  for (const YAML::Node& item : config["pwmOutput"]) {
    if (HoldsWhileSwitchClosed(item)) {
      buttons.insert(item["fastFlipSwitch"].as<uint32_t>());
    }
  }
  return buttons;
}

// A flipper winding: every coil a flipper button drives.
//
// That is the hold winding, and the power winding whether or not it has an
// EOS. Without one the power winding is a fixed pulse - its maxPulseTime -
// and taken on its own it would look like a sling; it is on the button of a
// hold winding, though, and the board treats it as a flipper's for the same
// reason (fastSwitchHoldsAnOutput). Left with the ROM and game-on while its
// hold winding went to the board, a flipper would be half one and half the
// other. A sling or a jet has a button of its own and is never one.
bool IsBoardFlipperOutput(const YAML::Node& item,
                          const std::set<uint32_t>& buttons) {
  if (ResolvePwmType(item["type"].as<std::string>()) != PWM_TYPE_SOLENOID) {
    return false;
  }
  const uint32_t button = item["fastFlipSwitch"].as<uint32_t>();
  return button != 0 && buttons.count(button) != 0;
}

// Board flippers have to work with nothing but the board they are on.
//
// The point of the mode is that no frame on the bus - a lost one, a resync, the
// ROM's own flipper pulses - can drop a flipper or raise it late. A button or
// an EOS on another board would put the bus right back in the loop, so such a
// game is refused rather than half done.
void ValidateBoardFlippers(const YAML::Node& config) {
  if (!BoardFlippersRequested(config)) {
    return;
  }

  std::unordered_map<uint32_t, uint8_t> switchBoard;
  for (const YAML::Node& item : config["switches"]) {
    switchBoard[item["number"].as<uint32_t>()] = item["board"].as<uint8_t>();
  }
  const YAML::Node switchMatrix = config["switchMatrix"];
  if (switchMatrix && HasSequenceItems(switchMatrix["switches"])) {
    const uint8_t board = switchMatrix["board"].as<uint8_t>();
    for (const YAML::Node& item : switchMatrix["switches"]) {
      switchBoard[item["number"].as<uint32_t>()] = board;
    }
  }

  const std::set<uint32_t> buttons = FlipperButtons(config);
  size_t flippers = 0;
  size_t index = 0;
  for (const YAML::Node& item : config["pwmOutput"]) {
    const std::string path = "pwmOutput[" + std::to_string(index++) + "]";
    if (!IsBoardFlipperOutput(item, buttons)) {
      continue;
    }
    ++flippers;
    const uint8_t board = item["board"].as<uint8_t>();
    std::vector<uint32_t> switches = ReadStopSwitches(item);
    switches.insert(switches.begin(), item["fastFlipSwitch"].as<uint32_t>());
    for (uint32_t number : switches) {
      const auto it = switchBoard.find(number);
      if (it == switchBoard.end()) {
        ThrowHardwareError(item, path,
                           "boardFlippers: switch " + std::to_string(number) +
                               " is not configured");
      }
      if (it->second != board) {
        ThrowHardwareError(
            item, path,
            "boardFlippers: switch " + std::to_string(number) +
                " is on board " + std::to_string(it->second) +
                ", the winding on board " + std::to_string(board) +
                "; a board flipper's button and EOS must be on its own board");
      }
    }
  }

  if (flippers == 0) {
    throw std::runtime_error(
        "invalid YAML configuration: boardFlippers is set, but no pwmOutput "
        "is a flipper winding: a coil with a fastFlipSwitch and an EOS, a "
        "hold power, holdWinding or no maxPulseTime");
  }
}

// A sling or a jet: a coil on a fast-flip switch that holds nothing.
//
// Since io-boards 0.5.5 the board kicks it for its minPulseTime from the
// moment the switch closes, whatever the leaf does meanwhile. With 0 it uses
// its own default, 30 ms, which is a guess that should not go unnoticed - so
// it is reported. Before, the kick lasted as long as the switch read closed,
// which a chattering leaf made the whole maxPulseTime.
void WarnAboutKicksWithoutLength(const YAML::Node& config) {
  const YAML::Node& pwmOutput = config["pwmOutput"];
  if (!HasSequenceItems(pwmOutput)) {
    return;
  }
  const std::set<uint32_t> buttons = FlipperButtons(config);
  size_t index = 0;
  for (const YAML::Node& item : pwmOutput) {
    const std::string itemPath = "pwmOutput[" + std::to_string(index++) + "]";
    if (ResolvePwmType(item["type"].as<std::string>()) != PWM_TYPE_SOLENOID) {
      continue;
    }
    const uint32_t button = item["fastFlipSwitch"].as<uint32_t>();
    if (button == 0 || buttons.count(button) != 0) {
      continue;
    }
    const std::string description =
        item["description"] ? item["description"].as<std::string>() : "";
    // Its cool-down is how soon its switch may fire it again; a kick rattles
    // the leaf shut, and one hit would be a burst without it. Without one the
    // board falls back to 100 ms (io-boards 0.5.12), the value the config tool
    // proposes - but a value nobody chose should not go unnoticed either.
    if (!item["coolDownTime"] || item["coolDownTime"].as<uint32_t>() == 0) {
      printf(
          "PPUC: WARNING: %s ('%s', number %u) is fired by its switch on the "
          "board but has no coolDownTime; the board waits 100 ms before the "
          "switch may fire it again. At %s.\n",
          itemPath.c_str(), description.c_str(),
          static_cast<unsigned>(item["number"].as<uint32_t>()),
          FormatYamlLocation(item.Mark()).c_str());
    }
    if (item["minPulseTime"].as<uint32_t>() > 0) {
      continue;
    }
    printf(
        "PPUC: WARNING: %s ('%s', number %u) is fired by switch %u on the "
        "board but has no minPulseTime, which is its kick length; the board "
        "uses 30 ms. At %s.\n",
        itemPath.c_str(), description.c_str(),
        static_cast<unsigned>(item["number"].as<uint32_t>()),
        static_cast<unsigned>(button), FormatYamlLocation(item.Mark()).c_str());
  }
}

bool PwmTypeNeedsThermalProtection(const std::string& type) {
  return ResolvePwmType(type) != PWM_TYPE_LAMP;
}

// Reports coils that nothing bounds.
//
// A solenoid needs at least one mechanism to stop it staying energised:
//
//   1. maxPulseTime > 0        - the board drops it after that long
//   2. hold power              - holdPower > 0 with holdPowerActivationTime,
//                                so it falls back to a current the coil can
//                                survive continuously
//   3. dualWinding: true       - the coil has its own hold winding, and its
//                                EOS contact transfers to it mechanically
//   4. holdWinding: true       - this *is* a hold winding, wound to sit
//                                energised for as long as the player holds the
//                                button. Bounding it would drop the flipper.
//
// With none of them, a single-winding coil that the ROM leaves on burns out,
// and takes the driver transistor and possibly more with it.
//
// This warns rather than rejects, for one release. Every existing game config
// predates the dualWinding field, so a correctly wired dual-wound flipper is
// indistinguishable from an unprotected kicker until those configs are
// re-exported. Refusing to start the machine over that would cost more than
// it protects. The intent is to make it an error once configs have caught up.
void WarnAboutUnprotectedSolenoids(const YAML::Node& config) {
  const YAML::Node& pwmOutput = config["pwmOutput"];
  if (!HasSequenceItems(pwmOutput)) {
    return;
  }

  size_t index = 0;
  for (const YAML::Node& item : pwmOutput) {
    const std::string itemPath = "pwmOutput[" + std::to_string(index++) + "]";

    if (!PwmTypeNeedsThermalProtection(item["type"].as<std::string>())) {
      continue;
    }

    const uint32_t maxPulseTime = item["maxPulseTime"].as<uint32_t>();
    const uint32_t holdPower = item["holdPower"].as<uint32_t>();
    const uint32_t holdPowerActivationTime =
        item["holdPowerActivationTime"].as<uint32_t>();
    const bool dualWinding =
        item["dualWinding"] && item["dualWinding"].as<bool>();
    const bool holdWinding =
        item["holdWinding"] && item["holdWinding"].as<bool>();

    if (maxPulseTime > 0 || (holdPower > 0 && holdPowerActivationTime > 0) ||
        dualWinding || holdWinding) {
      continue;
    }

    const std::string description =
        item["description"] ? item["description"].as<std::string>() : "";
    const uint32_t type = ResolvePwmType(item["type"].as<std::string>());

    if (type == PWM_TYPE_FLASHER) {
      // The board bounds a flasher bulb by its maxPulseTime, and without one
      // cuts it after a second (io-boards 0.5.12). That holds, but a value
      // nobody chose should not go unnoticed.
      printf(
          "PPUC: WARNING: %s ('%s', number %u) is a flasher bulb with no "
          "maxPulseTime; the board cuts it after 1000 ms (firmware 0.5.12; "
          "older firmware does not bound it at all). Set the longest it may "
          "stay lit. At %s.\n",
          itemPath.c_str(), description.c_str(),
          static_cast<unsigned>(item["number"].as<uint32_t>()),
          FormatYamlLocation(item.Mark()).c_str());
      continue;
    }
    if (type == PWM_TYPE_SHAKER) {
      // The effects engine drives a shaker, from its effects only; no pulse
      // limit applies to it. Deferred (ppuc docs/STABILIZATION_PLAN.md 4.10).
      printf(
          "PPUC: WARNING: %s ('%s', number %u) is a shaker: the board drives "
          "it from its effects only, and nothing on the board bounds it; "
          "maxPulseTime does not apply. At %s.\n",
          itemPath.c_str(), description.c_str(),
          static_cast<unsigned>(item["number"].as<uint32_t>()),
          FormatYamlLocation(item.Mark()).c_str());
      continue;
    }

    printf(
        "PPUC: WARNING: %s ('%s', number %u) has no thermal protection: "
        "maxPulseTime is 0, holdPower is 0 and dualWinding is not set.\n"
        "PPUC: WARNING: nothing bounds how long this device can stay "
        "energised. Set maxPulseTime, or holdPower together with "
        "holdPowerActivationTime, or declare 'dualWinding: true' if this coil "
        "has its own hold winding and an EOS contact, or 'holdWinding: true' "
        "if this output is itself the hold winding of a separately driven "
        "pair. At %s.\n",
        itemPath.c_str(), description.c_str(),
        static_cast<unsigned>(item["number"].as<uint32_t>()),
        FormatYamlLocation(item.Mark()).c_str());
  }
}

bool IsDecimalScalar(const std::string& value) {
  return !value.empty() &&
         std::all_of(value.begin(), value.end(), [](unsigned char c) {
           return std::isdigit(c) != 0;
         });
}

uint32_t ResolveLedEffectMode(const YAML::Node& node) {
  const std::string value = node.as<std::string>();
  if (IsDecimalScalar(value)) {
    return node.as<uint32_t>();
  }

  const std::optional<uint32_t> mode = ppuc::LedEffectModeByName(value);
  if (!mode) {
    throw YAML::Exception(node.Mark(), "unknown LED effect '" + value + "'");
  }
  return *mode;
}

uint32_t ResolvePwmEffectMode(const YAML::Node& node) {
  const std::string value = node.as<std::string>();
  if (IsDecimalScalar(value)) {
    return node.as<uint32_t>();
  }

  static const std::unordered_map<std::string, uint32_t> kModes = {
      {"sine", PWM_EFFECT_SINE},
      {"ramp_down_stop", PWM_EFFECT_RAMP_DOWN_STOP},
      {"impulse", PWM_EFFECT_IMPULSE},
  };

  const auto it = kModes.find(value);
  if (it == kModes.end()) {
    throw YAML::Exception(node.Mark(), "unknown PWM effect '" + value + "'");
  }
  return it->second;
}
}  // namespace

uint32_t PPUC::ResolveSwitchDebounceMode(const YAML::Node& node) {
  if (!node) {
    return SWITCH_DEBOUNCE_STANDARD;
  }

  const std::string value = node.as<std::string>();
  if (IsDecimalScalar(value)) {
    return node.as<uint32_t>();
  }

  static const std::unordered_map<std::string, uint32_t> kModes = {
      {"standard", SWITCH_DEBOUNCE_STANDARD},
      {"fastFlip", SWITCH_DEBOUNCE_FAST_FLIP},
      {"fast_flip", SWITCH_DEBOUNCE_FAST_FLIP},
  };

  const auto it = kModes.find(value);
  if (it == kModes.end()) {
    throw YAML::Exception(node.Mark(),
                          "unknown switch debounce mode '" + value + "'");
  }
  return it->second;
}

void SendNamedEffectTriggerConfig(RS485Comm* comm, const YAML::Node& effectNode,
                                  uint32_t type, uint8_t board,
                                  uint32_t port) {
  if (!comm || !effectNode || !effectNode["name"]) {
    return;
  }

  const std::string name = effectNode["name"].as<std::string>();
  if (name.find_first_not_of(" \t\r\n") == std::string::npos) {
    return;
  }

  const uint32_t value = effectNode["value"] ? effectNode["value"].as<uint32_t>()
                                             : 1u;
  const uint32_t number = HashNamedTriggerId(name.c_str());

  uint8_t index = 0;
  comm->SendConfigEvent(new ConfigEvent(board, (uint8_t)CONFIG_TOPIC_TRIGGER,
                                        index++, (uint8_t)CONFIG_TOPIC_PORT,
                                        port));
  comm->SendConfigEvent(new ConfigEvent(board, (uint8_t)CONFIG_TOPIC_TRIGGER,
                                        index++, (uint8_t)CONFIG_TOPIC_TYPE,
                                        type));
  comm->SendConfigEvent(new ConfigEvent(board, (uint8_t)CONFIG_TOPIC_TRIGGER,
                                        index++, (uint8_t)CONFIG_TOPIC_SOURCE,
                                        EVENT_SOURCE_EFFECT));
  comm->SendConfigEvent(new ConfigEvent(board, (uint8_t)CONFIG_TOPIC_TRIGGER,
                                        index++, (uint8_t)CONFIG_TOPIC_NUMBER,
                                        number));
  comm->SendConfigEvent(new ConfigEvent(board, (uint8_t)CONFIG_TOPIC_TRIGGER,
                                        index++, (uint8_t)CONFIG_TOPIC_VALUE,
                                        value));
}

uint32_t ResolveSimpleTriggerSource(const std::string& source) {
  if (source == "switch") {
    return EVENT_SOURCE_SWITCH;
  }
  if (source == "lamp" || source == "light") {
    return EVENT_SOURCE_LIGHT;
  }
  throw std::runtime_error("unsupported simple trigger source '" + source +
                           "'");
}

void SendSimpleEffectTriggerConfig(RS485Comm* comm, const YAML::Node& effectNode,
                                   uint32_t type, uint8_t board,
                                   uint32_t port,
                                   const std::string& context) {
  if (!comm || !effectNode || !effectNode["simpleTrigger"]) {
    return;
  }

  const YAML::Node trigger = effectNode["simpleTrigger"];
  const uint32_t source =
      ResolveSimpleTriggerSource(trigger["source"].as<std::string>());
  uint32_t number = trigger["number"].as<uint32_t>();
  if (source == EVENT_SOURCE_LIGHT && number <= 0xFFFF) {
    number = comm->LampNumberOnBus(static_cast<uint16_t>(number));
  }
  const uint32_t value = trigger["value"].as<uint32_t>();
  if (value > 1) {
    throw std::runtime_error("invalid YAML configuration: " + context +
                             ".simpleTrigger.value must be 0 or 1");
  }

  uint8_t index = 0;
  comm->SendConfigEvent(new ConfigEvent(board, (uint8_t)CONFIG_TOPIC_TRIGGER,
                                        index++, (uint8_t)CONFIG_TOPIC_PORT,
                                        port));
  comm->SendConfigEvent(new ConfigEvent(board, (uint8_t)CONFIG_TOPIC_TRIGGER,
                                        index++, (uint8_t)CONFIG_TOPIC_TYPE,
                                        type));
  comm->SendConfigEvent(new ConfigEvent(board, (uint8_t)CONFIG_TOPIC_TRIGGER,
                                        index++, (uint8_t)CONFIG_TOPIC_SOURCE,
                                        source));
  comm->SendConfigEvent(new ConfigEvent(board, (uint8_t)CONFIG_TOPIC_TRIGGER,
                                        index++, (uint8_t)CONFIG_TOPIC_NUMBER,
                                        number));
  comm->SendConfigEvent(new ConfigEvent(board, (uint8_t)CONFIG_TOPIC_TRIGGER,
                                        index++, (uint8_t)CONFIG_TOPIC_VALUE,
                                        value));
}

void PPUC::SendLedConfigBlock(const YAML::Node& items, uint32_t type,
                              uint8_t board, uint32_t port) {
  if (HasSequenceItems(items)) {
    size_t itemIndex = 0;
    for (YAML::Node n_item : items) {
      const std::string context =
          LedConfigItemContext(n_item, type, board, port, itemIndex);
      ++itemIndex;

      if (AbortConfigurationEarly()) {
        return;
      }
      const std::string description =
          ReadRequiredYamlField<std::string>(n_item, "description", context);
      if (m_debug) {
        // @todo user logger
        printf("Description: %s\n", description.c_str());
      }

      const uint32_t ledNumber =
          ReadRequiredYamlField<uint32_t>(n_item, "ledNumber", context);
      const auto onBus = [this](uint32_t lamp) {
        return m_pRS485Comm->LampNumberOnBus(static_cast<uint16_t>(lamp));
      };

      uint32_t sentType = type;
      uint32_t number = 0;
      uint32_t color = 0xFFFFFF;
      if (type == LED_TYPE_LAMP && FollowsThreeLamps(n_item)) {
        const RgbLamps lamps = ReadRgbLamps(n_item);
        if (MixesColors(n_item)) {
          number = onBus(PlanOwnLamps(m_ppucConfig).NumberOf(n_item));
        } else {
          sentType = LED_TYPE_RGB_LAMPS;
          number = RgbLampsPack(static_cast<uint8_t>(onBus(lamps.red)),
                                static_cast<uint8_t>(onBus(lamps.green)),
                                static_cast<uint8_t>(onBus(lamps.blue)));
        }
        // Three lamps to whoever lists or tests them, each in its color.
        m_lamps.push_back(PPUCLamp(board, port, (uint8_t)type,
                                   static_cast<uint16_t>(lamps.red),
                                   description + " (red)", 0xFF0000));
        m_lamps.push_back(PPUCLamp(board, port, (uint8_t)type,
                                   static_cast<uint16_t>(lamps.green),
                                   description + " (green)", 0x00FF00));
        m_lamps.push_back(PPUCLamp(board, port, (uint8_t)type,
                                   static_cast<uint16_t>(lamps.blue),
                                   description + " (blue)", 0x0000FF));
      } else {
        number = ReadRequiredYamlField<uint32_t>(n_item, "number", context);
        color = ParseRequiredHexColorField(n_item, "color", context);
        m_lamps.push_back(PPUCLamp(board, port, (uint8_t)type,
                                   static_cast<uint16_t>(number), description,
                                   color));
        if (type == LED_TYPE_LAMP) {
          number = onBus(number);
        }
      }

      uint8_t index = 0;
      m_pRS485Comm->SendConfigEvent(
          new ConfigEvent(board, (uint8_t)CONFIG_TOPIC_LAMPS, index++,
                          (uint8_t)CONFIG_TOPIC_PORT, port));
      m_pRS485Comm->SendConfigEvent(
          new ConfigEvent(board, (uint8_t)CONFIG_TOPIC_LAMPS, index++,
                          (uint8_t)CONFIG_TOPIC_TYPE, sentType));
      m_pRS485Comm->SendConfigEvent(new ConfigEvent(
          board, (uint8_t)CONFIG_TOPIC_LAMPS, index++,
          (uint8_t)CONFIG_TOPIC_NUMBER, number));
      m_pRS485Comm->SendConfigEvent(
          new ConfigEvent(board, (uint8_t)CONFIG_TOPIC_LAMPS, index++,
                          (uint8_t)CONFIG_TOPIC_LED_NUMBER, ledNumber));

      m_pRS485Comm->SendConfigEvent(
          new ConfigEvent(board, (uint8_t)CONFIG_TOPIC_LAMPS, index++,
                          (uint8_t)CONFIG_TOPIC_COLOR, color));
    }
  }
}

void PPUC::SetBeforeConfigurationHook(std::function<bool()> hook) {
  m_beforeConfigurationHook = std::move(hook);
}

bool PPUC::Connect() {
  m_stoppedBeforeConfiguration = false;
  try {
    ValidatePpucConfiguration(m_ppucConfig);
  } catch (const std::exception& e) {
    printf("PPUC: %s\n", e.what());
    return false;
  }

  if (!m_pRS485Comm->Connect(m_serial.c_str())) {
    return false;
  }
  // The boards forget what they showed too.
  m_pCpuLeds->Reset();
  {
    std::lock_guard<std::mutex> lock(m_lampMixerMutex);
    m_pLampMixer->Reset();
  }

  auto startupAttempt = [this]() -> bool {
    m_coils.clear();
    m_lamps.clear();
    m_switches.clear();

    // Boards declared `virtual: true`: the host plays them (a ROM-less game's
    // tilt inhibit switch). Nothing on the bus answers for them, so nothing is
    // sent to them, from the first frame on and after SetSkippedBoards() too.
    // They stay in the switch chain like any polled board.
    std::set<uint8_t> hostOwnedBoards;
    for (YAML::Node n_board : m_ppucConfig["boards"]) {
      if (n_board["virtual"] && n_board["virtual"].as<bool>()) {
        hostOwnedBoards.insert(n_board["number"].as<uint8_t>());
      }
    }
    auto isSkippedBoard = [this, &hostOwnedBoards](uint8_t boardNumber) {
      return m_skippedBoards.count(boardNumber) != 0 ||
             hostOwnedBoards.count(boardNumber) != 0;
    };

    uint8_t index = 0;
    // Kept apart while walking the config so the chain can be built with the
    // slow boards in front - the poll loop can only skip a prefix.
    std::vector<uint8_t> switchBoards;
    std::vector<uint8_t> slowSwitchBoards;
    // Boards that answer first among those polled every chain. See below.
    std::vector<uint8_t> firstSwitchBoards;
    std::set<uint16_t> coilNumbers;
    std::set<uint16_t> lampNumbers;
    std::set<uint16_t> switchNumbers;
    std::set<uint16_t> buttonSwitchNumbers;
    std::unordered_map<uint8_t, std::vector<uint16_t>> switchNumbersByBoard;
    const YAML::Node& boards = m_ppucConfig["boards"];
    std::vector<uint8_t> configuredBoards;
    for (YAML::Node n_board : boards) {
      const uint8_t boardNumber = n_board["number"].as<uint8_t>();
      configuredBoards.push_back(boardNumber);
      if (m_skippedBoards.count(boardNumber) != 0) {
        continue;
      }

      if (hostOwnedBoards.count(boardNumber) != 0) {
        // Declared virtual rather than merely absent. Switches on such a board
        // have no wiring; the host drives them with SetSwitchState and every
        // real board consumes them off the bus. Relying on a board "happening
        // not to answer" would be fragile in exactly the way that produces a
        // machine where tilt silently does nothing.
        //
        // Before anything is sent to it: a config frame nobody acknowledges
        // ends the startup. This used to come after the board's platform,
        // coin door, game-on and tilt frames, and SetSkippedBoards() below
        // dropped it again before its switches were sent, so a game with a
        // host-owned board started only where something answered in its place.
        m_pRS485Comm->AddSkippedBoard(boardNumber);
      }

      m_pRS485Comm->SendConfigEvent(new ConfigEvent(
          boardNumber, (uint8_t)CONFIG_TOPIC_PLATFORM, 0,
          (uint8_t)CONFIG_TOPIC_PLATFORM, m_platform));

      // Zero when the door switch sits on a board that is not present.
      //
      // A board gates high power on this switch, and it can only learn the
      // switch's state from that board's own switch replies - a host-side
      // virtualized state never reaches it. Naming a switch nobody can report
      // would leave every board holding high power off forever. Zero means "no
      // coin door here", which the boards treat as closed.
      const uint8_t configuredCoinDoorSwitch =
          m_ppucConfig["coinDoorClosedSwitch"].as<uint8_t>();
      // Decided from the skipped-board set rather than from switch
      // virtualization: which boards are present is not yet established while
      // configuration is still being sent, so IsSwitchVirtualized() answers
      // false here for a switch that will end up virtual.
      bool coinDoorBoardPresent = false;
      const YAML::Node& allSwitches = m_ppucConfig["switches"];
      if (HasSequenceItems(allSwitches)) {
        for (YAML::Node n_switch : allSwitches) {
          if (n_switch["number"].as<uint16_t>() != configuredCoinDoorSwitch) {
            continue;
          }
          coinDoorBoardPresent =
              !isSkippedBoard(n_switch["board"].as<uint8_t>());
          break;
        }
      }
      const uint8_t coinDoorForBoards =
          coinDoorBoardPresent ? configuredCoinDoorSwitch : 0;
      m_pRS485Comm->SendConfigEvent(new ConfigEvent(
          boardNumber, (uint8_t)CONFIG_TOPIC_COIN_DOOR_CLOSED_SWITCH, 0,
          (uint8_t)CONFIG_TOPIC_NUMBER, coinDoorForBoards));
      m_coinDoorClosedSwitch =
          m_ppucConfig["coinDoorClosedSwitch"].as<uint8_t>();

      m_pRS485Comm->SendConfigEvent(
          new ConfigEvent(boardNumber,
                          (uint8_t)CONFIG_TOPIC_GAME_ON_SOLENOID, 0,
                          (uint8_t)CONFIG_TOPIC_NUMBER,
                          m_ppucConfig["gameOnSolenoid"].as<uint8_t>()));
      m_gameOnSolenoid = m_ppucConfig["gameOnSolenoid"].as<uint8_t>();

      // A switch the host asserts while the machine is tilted. While it is
      // closed, boards inhibit their fast-flip outputs locally, which is the
      // only way to drop a flipper the player is holding. Optional: a machine
      // without one still runs, it just cannot kill the flippers on tilt.
      if (m_tiltSwitch != 0) {
        m_pRS485Comm->SendConfigEvent(new ConfigEvent(
            boardNumber, (uint8_t)CONFIG_TOPIC_TILT_SWITCH, 0,
            (uint8_t)CONFIG_TOPIC_NUMBER, m_tiltSwitch));
      }

      if (n_board["pollEvents"].as<bool>()) {
        m_pRS485Comm->RegisterSwitchBoard(boardNumber);
        const bool slow =
            n_board["slowSwitches"] && n_board["slowSwitches"].as<bool>();
        const bool first =
            n_board["firstInChain"] && n_board["firstInChain"].as<bool>();
        if (slow) {
          if (first) {
            printf(
                "PPUC: WARNING: board %u is marked both slowSwitches and "
                "firstInChain; slowSwitches wins.\n",
                (unsigned)boardNumber);
          }
          slowSwitchBoards.push_back(boardNumber);
        } else if (first) {
          firstSwitchBoards.push_back(boardNumber);
        } else {
          switchBoards.push_back(boardNumber);
        }
      }

      if (AbortConfigurationEarly()) {
        return false;
      }
    }

    if (AbortConfigurationEarly()) {
      return false;
    }

    coilNumbers.insert(m_gameOnSolenoid);

    const YAML::Node& switchMatrix = m_ppucConfig["switchMatrix"];
    if (switchMatrix) {
      const YAML::Node& matrixSwitches = switchMatrix["switches"];
      if (HasSequenceItems(matrixSwitches)) {
        for (YAML::Node n_switch : matrixSwitches) {
          const uint16_t switchNumber = n_switch["number"].as<uint16_t>();
          switchNumbers.insert(switchNumber);
          if (n_switch["button"] && n_switch["button"].as<bool>()) {
            buttonSwitchNumbers.insert(switchNumber);
          }
          switchNumbersByBoard[n_switch["board"].as<uint8_t>()].push_back(
              switchNumber);
        }
      }
    }

    const YAML::Node& switches = m_ppucConfig["switches"];
    if (HasSequenceItems(switches)) {
      for (YAML::Node n_switch : switches) {
        const uint16_t switchNumber = n_switch["number"].as<uint16_t>();
        switchNumbers.insert(switchNumber);
        if (n_switch["button"] && n_switch["button"].as<bool>()) {
          buttonSwitchNumbers.insert(switchNumber);
        }
        switchNumbersByBoard[n_switch["board"].as<uint8_t>()].push_back(
            switchNumber);
      }
    }

    const YAML::Node& pwmOutput = m_ppucConfig["pwmOutput"];
    const OwnLamps ownLamps = PlanOwnLamps(m_ppucConfig);
    if (HasSequenceItems(pwmOutput)) {
      for (YAML::Node n_pwmOutput : pwmOutput) {
        if (isSkippedBoard(n_pwmOutput["board"].as<uint8_t>())) {
          continue;
        }
        std::string c_type = n_pwmOutput["type"].as<std::string>();
        const uint16_t number = n_pwmOutput["number"].as<uint16_t>();
        if (IsGiOutput(n_pwmOutput)) {
          lampNumbers.insert(ownLamps.NumberOfGi(n_pwmOutput));
        } else if (strcmp(c_type.c_str(), "lamp") == 0) {
          lampNumbers.insert(number);
        } else {
          coilNumbers.insert(number);
        }
      }
    }

    const YAML::Node& lampMatrix = m_ppucConfig["lampMatrix"];
    const bool sendLampMatrix =
        lampMatrix && HasSequenceItems(lampMatrix["lamps"]) &&
        !isSkippedBoard(lampMatrix["board"].as<uint8_t>());
    if (sendLampMatrix) {
      for (YAML::Node n_lamp : lampMatrix["lamps"]) {
        lampNumbers.insert(n_lamp["number"].as<uint16_t>());
      }
    }

    const YAML::Node& ledStripes = m_ppucConfig["ledStripes"];
    if (HasSequenceItems(ledStripes)) {
      const OwnLamps& mixed = ownLamps;
      lampNumbers.insert(mixed.triggers.begin(), mixed.triggers.end());
      for (YAML::Node n_ledStripe : ledStripes) {
        if (isSkippedBoard(n_ledStripe["board"].as<uint8_t>())) {
          continue;
        }
        const YAML::Node& lamps = n_ledStripe["lamps"];
        if (HasSequenceItems(lamps)) {
          for (YAML::Node n_lamp : lamps) {
            if (MixesColors(n_lamp)) {
              lampNumbers.insert(mixed.NumberOf(n_lamp));
            } else if (FollowsThreeLamps(n_lamp)) {
              const RgbLamps rgb = ReadRgbLamps(n_lamp);
              for (uint32_t lamp : {rgb.red, rgb.green, rgb.blue}) {
                lampNumbers.insert(static_cast<uint16_t>(lamp));
              }
            } else {
              lampNumbers.insert(n_lamp["number"].as<uint16_t>());
            }
          }
        }
        const YAML::Node& flashers = n_ledStripe["flashers"];
        if (HasSequenceItems(flashers)) {
          for (YAML::Node n_flasher : flashers) {
            coilNumbers.insert(n_flasher["number"].as<uint16_t>());
          }
        }
      }
    }

    std::vector<uint16_t> coilMapping(coilNumbers.begin(), coilNumbers.end());
    std::vector<uint16_t> lampMapping(lampNumbers.begin(), lampNumbers.end());
    std::vector<uint16_t> switchMapping(switchNumbers.begin(),
                                        switchNumbers.end());

    ppuc::v2::RuntimeConfig runtimeConfig;
    runtimeConfig.coilBits =
        std::max<uint16_t>(1, static_cast<uint16_t>(coilMapping.size()));
    runtimeConfig.lampBits =
        std::max<uint16_t>(1, static_cast<uint16_t>(lampMapping.size()));
    runtimeConfig.switchBits =
        std::max<uint16_t>(1, static_cast<uint16_t>(switchMapping.size()));
    runtimeConfig.coilBits =
        std::min<uint16_t>(runtimeConfig.coilBits, ppuc::v2::kMaxCoilBits);
    runtimeConfig.lampBits =
        std::min<uint16_t>(runtimeConfig.lampBits, ppuc::v2::kMaxLampBits);
    runtimeConfig.switchBits =
        std::min<uint16_t>(runtimeConfig.switchBits, ppuc::v2::kMaxSwitchBits);
    coilMapping.resize(runtimeConfig.coilBits);
    lampMapping.resize(runtimeConfig.lampBits);
    switchMapping.resize(runtimeConfig.switchBits);
    if (m_debug) {
      for (const uint16_t lamp : lampMapping) {
        const uint16_t onBus = m_pRS485Comm->LampNumberOnBus(lamp);
        if (onBus != lamp) {
          printf("PPUC: lamp %u is %u on the bus\n", (unsigned)lamp,
                 (unsigned)onBus);
        }
      }
    }
    m_pRS485Comm->SetMappings(coilMapping, lampMapping, switchMapping);
    m_pRS485Comm->SetRuntimeConfig(runtimeConfig);
    m_pRS485Comm->SetConfiguredBoards(configuredBoards);
    m_pRS485Comm->SetSwitchNumbersByBoard(switchNumbersByBoard);
    m_pRS485Comm->SetButtonSwitchNumbers(buttonSwitchNumbers);
    std::set<uint8_t> boardsNotOnTheBus = m_skippedBoards;
    boardsNotOnTheBus.insert(hostOwnedBoards.begin(), hostOwnedBoards.end());
    m_pRS485Comm->SetSkippedBoards(boardsNotOnTheBus);

    // Send switch matrix configuration to I/O boards
    // IMPORTANT: This must be done before sending individual switch configs
    // because the existence of a switch matrix changes the amount of dedicated
    // switches available.
    if (switchMatrix &&
        !isSkippedBoard(switchMatrix["board"].as<uint8_t>())) {
      index = 0;
      m_pRS485Comm->SendConfigEvent(
          new ConfigEvent(switchMatrix["board"].as<uint8_t>(),
                          (uint8_t)CONFIG_TOPIC_SWITCH_MATRIX, index++,
                          (uint8_t)CONFIG_TOPIC_ACTIVE_LOW,
                          switchMatrix["activeLow"].as<bool>()));
      m_pRS485Comm->SendConfigEvent(
          new ConfigEvent(switchMatrix["board"].as<uint8_t>(),
                          (uint8_t)CONFIG_TOPIC_SWITCH_MATRIX, index++,
                          (uint8_t)CONFIG_TOPIC_NUM_ROWS,
                          switchMatrix["rows"].as<uint8_t>()));
      // Only when set: a board then keeps its defaults, and firmware before
      // 0.5.13, which knows neither key, gets nothing it ignores.
      if (switchMatrix["strobeTime"]) {
        m_pRS485Comm->SendConfigEvent(new ConfigEvent(
            switchMatrix["board"].as<uint8_t>(),
            (uint8_t)CONFIG_TOPIC_SWITCH_MATRIX, index++,
            (uint8_t)CONFIG_TOPIC_STROBE_TIME,
            switchMatrix["strobeTime"].as<uint32_t>()));
      }
      if (switchMatrix["readDelay"]) {
        m_pRS485Comm->SendConfigEvent(new ConfigEvent(
            switchMatrix["board"].as<uint8_t>(),
            (uint8_t)CONFIG_TOPIC_SWITCH_MATRIX, index++,
            (uint8_t)CONFIG_TOPIC_READ_DELAY,
            switchMatrix["readDelay"].as<uint32_t>()));
      }

      const YAML::Node& switches = switchMatrix["switches"];
      if (HasSequenceItems(switches)) {
        for (YAML::Node n_switch : switches) {
          if (m_debug) {
            // @todo user logger
            printf("Description: %s\n",
                   n_switch["description"].as<std::string>().c_str());
          }

          if (!isSkippedBoard(n_switch["board"].as<uint8_t>())) {
            index = 0;
            m_pRS485Comm->SendConfigEvent(new ConfigEvent(
                n_switch["board"].as<uint8_t>(),
                (uint8_t)CONFIG_TOPIC_SWITCH_MATRIX, index++,
                (uint8_t)CONFIG_TOPIC_PORT, n_switch["port"].as<uint32_t>()));
            m_pRS485Comm->SendConfigEvent(new ConfigEvent(
                n_switch["board"].as<uint8_t>(),
                (uint8_t)CONFIG_TOPIC_SWITCH_MATRIX, index++,
                (uint8_t)CONFIG_TOPIC_NUMBER,
                n_switch["number"].as<uint32_t>()));
          }

          m_switches.push_back(PPUCSwitch(
              n_switch["board"].as<uint8_t>(), n_switch["port"].as<uint8_t>(),
              n_switch["number"].as<uint8_t>(),
              n_switch["description"].as<std::string>(),
              n_switch["button"] && n_switch["button"].as<bool>()));
        }
      }
    }

    if (AbortConfigurationEarly()) {
      return false;
    }

    // Send switch configuration to I/O boards
    if (HasSequenceItems(switches)) {
      for (YAML::Node n_switch : switches) {
        if (m_debug) {
          // @todo user logger
          printf("Description: %s\n",
                 n_switch["description"].as<std::string>().c_str());
        }

        if (!isSkippedBoard(n_switch["board"].as<uint8_t>())) {
          index = 0;
          m_pRS485Comm->SendConfigEvent(new ConfigEvent(
              n_switch["board"].as<uint8_t>(), (uint8_t)CONFIG_TOPIC_SWITCHES,
              index++, (uint8_t)CONFIG_TOPIC_PORT,
              n_switch["port"].as<uint32_t>()));
          m_pRS485Comm->SendConfigEvent(new ConfigEvent(
              n_switch["board"].as<uint8_t>(), (uint8_t)CONFIG_TOPIC_SWITCHES,
              index++, (uint8_t)CONFIG_TOPIC_NUMBER,
              n_switch["number"].as<uint32_t>()));
          m_pRS485Comm->SendConfigEvent(new ConfigEvent(
              n_switch["board"].as<uint8_t>(), (uint8_t)CONFIG_TOPIC_SWITCHES,
              index++, (uint8_t)CONFIG_TOPIC_DEBOUNCE_TIME,
              n_switch["debounce"].as<uint32_t>()));
          YAML::Node debounceMode =
              n_switch["debounceMode"] ? n_switch["debounceMode"]
                                       : n_switch["debounce_mode"];
          m_pRS485Comm->SendConfigEvent(new ConfigEvent(
              n_switch["board"].as<uint8_t>(), (uint8_t)CONFIG_TOPIC_SWITCHES,
              index++, (uint8_t)CONFIG_TOPIC_MODE,
              ResolveSwitchDebounceMode(debounceMode)));
        }

        m_switches.push_back(PPUCSwitch(
            n_switch["board"].as<uint8_t>(), n_switch["port"].as<uint8_t>(),
            n_switch["number"].as<uint8_t>(),
            n_switch["description"].as<std::string>(),
            n_switch["button"] && n_switch["button"].as<bool>()));

        if (AbortConfigurationEarly()) {
          return false;
        }
      }
    }

    if (AbortConfigurationEarly()) {
      return false;
    }

    // Send PWM configuration to I/O boards
    if (HasSequenceItems(pwmOutput)) {
      for (YAML::Node n_pwmOutput : pwmOutput) {
        if (isSkippedBoard(n_pwmOutput["board"].as<uint8_t>())) {
          continue;
        }
        if (m_debug) {
          // @todo user logger
          printf("Description: %s\n",
                 n_pwmOutput["description"].as<std::string>().c_str());
        }

        index = 0;
        m_pRS485Comm->SendConfigEvent(new ConfigEvent(
            n_pwmOutput["board"].as<uint8_t>(), (uint8_t)CONFIG_TOPIC_PWM,
            index++, (uint8_t)CONFIG_TOPIC_PORT,
            n_pwmOutput["port"].as<uint32_t>()));
        m_pRS485Comm->SendConfigEvent(new ConfigEvent(
            n_pwmOutput["board"].as<uint8_t>(), (uint8_t)CONFIG_TOPIC_PWM,
            index++, (uint8_t)CONFIG_TOPIC_NUMBER,
            IsGiOutput(n_pwmOutput)
                ? m_pRS485Comm->LampNumberOnBus(
                      ownLamps.NumberOfGi(n_pwmOutput))
            : n_pwmOutput["type"].as<std::string>() == "lamp"
                ? m_pRS485Comm->LampNumberOnBus(
                      n_pwmOutput["number"].as<uint16_t>())
                : n_pwmOutput["number"].as<uint32_t>()));
        m_pRS485Comm->SendConfigEvent(new ConfigEvent(
            n_pwmOutput["board"].as<uint8_t>(), (uint8_t)CONFIG_TOPIC_PWM,
            index++, (uint8_t)CONFIG_TOPIC_POWER,
            n_pwmOutput["power"].as<uint32_t>()));
        m_pRS485Comm->SendConfigEvent(new ConfigEvent(
            n_pwmOutput["board"].as<uint8_t>(), (uint8_t)CONFIG_TOPIC_PWM,
            index++, (uint8_t)CONFIG_TOPIC_MIN_PULSE_TIME,
            n_pwmOutput["minPulseTime"].as<uint32_t>()));
        m_pRS485Comm->SendConfigEvent(new ConfigEvent(
            n_pwmOutput["board"].as<uint8_t>(), (uint8_t)CONFIG_TOPIC_PWM,
            index++, (uint8_t)CONFIG_TOPIC_MAX_PULSE_TIME,
            n_pwmOutput["maxPulseTime"].as<uint32_t>()));
        m_pRS485Comm->SendConfigEvent(new ConfigEvent(
            n_pwmOutput["board"].as<uint8_t>(), (uint8_t)CONFIG_TOPIC_PWM,
            index++, (uint8_t)CONFIG_TOPIC_HOLD_POWER,
            n_pwmOutput["holdPower"].as<uint32_t>()));
        m_pRS485Comm->SendConfigEvent(new ConfigEvent(
            n_pwmOutput["board"].as<uint8_t>(), (uint8_t)CONFIG_TOPIC_PWM,
            index++, (uint8_t)CONFIG_TOPIC_HOLD_POWER_ACTIVATION_TIME,
            n_pwmOutput["holdPowerActivationTime"].as<uint32_t>()));
        const uint32_t fastSwitch =
            m_disableFastFlipForTests ? 0u
                                      : n_pwmOutput["fastFlipSwitch"].as<uint32_t>();
        m_pRS485Comm->SendConfigEvent(new ConfigEvent(
            n_pwmOutput["board"].as<uint8_t>(), (uint8_t)CONFIG_TOPIC_PWM,
            index++, (uint8_t)CONFIG_TOPIC_FAST_SWITCH, fastSwitch));

        // Before the type, always: the board registers the output when the
        // type arrives, and anything sent afterwards lands on the next one.
        const std::vector<uint32_t> stopSwitches =
            ReadStopSwitches(n_pwmOutput);
        for (size_t s = 0; s < kMaxStopSwitchesPerOutput; ++s) {
          const uint32_t number = s < stopSwitches.size() ? stopSwitches[s] : 0;
          m_pRS485Comm->SendConfigEvent(new ConfigEvent(
              n_pwmOutput["board"].as<uint8_t>(), (uint8_t)CONFIG_TOPIC_PWM,
              index++,
              (uint8_t)(s == 0 ? CONFIG_TOPIC_STOP_SWITCH
                               : CONFIG_TOPIC_STOP_SWITCH_2),
              number));
        }

        const bool ignoreGameOn = n_pwmOutput["ignoreGameOn"] &&
                                  n_pwmOutput["ignoreGameOn"].as<bool>();
        m_pRS485Comm->SendConfigEvent(new ConfigEvent(
            n_pwmOutput["board"].as<uint8_t>(), (uint8_t)CONFIG_TOPIC_PWM,
            index++, (uint8_t)CONFIG_TOPIC_IGNORE_GAME_ON,
            ignoreGameOn ? 1u : 0u));

        // A bench test runs without fast flip, so without board flippers too.
        const bool boardFlipper =
            !m_disableFastFlipForTests && IsBoardFlipperCoil(
                n_pwmOutput["number"].as<uint16_t>());
        m_pRS485Comm->SendConfigEvent(new ConfigEvent(
            n_pwmOutput["board"].as<uint8_t>(), (uint8_t)CONFIG_TOPIC_PWM,
            index++, (uint8_t)CONFIG_TOPIC_BOARD_FLIPPER,
            boardFlipper ? 1u : 0u));

        // Always sent, 0 included: a re-sent configuration must clear an
        // earlier value. Firmware before 0.5.12 ignores the key.
        const uint32_t coolDown = n_pwmOutput["coolDownTime"]
                                      ? n_pwmOutput["coolDownTime"].as<uint32_t>()
                                      : 0u;
        m_pRS485Comm->SendConfigEvent(new ConfigEvent(
            n_pwmOutput["board"].as<uint8_t>(), (uint8_t)CONFIG_TOPIC_PWM,
            index++, (uint8_t)CONFIG_TOPIC_COOL_DOWN_TIME, coolDown));

        std::string c_type = n_pwmOutput["type"].as<std::string>();
        uint32_t type = ResolvePwmType(c_type);
        m_pRS485Comm->SendConfigEvent(new ConfigEvent(
            n_pwmOutput["board"].as<uint8_t>(), (uint8_t)CONFIG_TOPIC_PWM,
            index++, (uint8_t)CONFIG_TOPIC_TYPE, type));

        const YAML::Node& pwm_effects = n_pwmOutput["effects"];
        if (HasSequenceItems(pwm_effects)) {
          for (YAML::Node n_pwm_effect : pwm_effects) {
            index = 0;
            m_pRS485Comm->SendConfigEvent(
                new ConfigEvent(n_pwmOutput["board"].as<uint8_t>(),
                                (uint8_t)CONFIG_TOPIC_PWM_EFFECT, index++,
                                (uint8_t)CONFIG_TOPIC_PORT,
                                n_pwmOutput["port"].as<uint32_t>()));
            m_pRS485Comm->SendConfigEvent(
                new ConfigEvent(n_pwmOutput["board"].as<uint8_t>(),
                                (uint8_t)CONFIG_TOPIC_PWM_EFFECT, index++,
                                (uint8_t)CONFIG_TOPIC_DURATION,
                                n_pwm_effect["duration"].as<uint32_t>()));
            m_pRS485Comm->SendConfigEvent(
                new ConfigEvent(n_pwmOutput["board"].as<uint8_t>(),
                                (uint8_t)CONFIG_TOPIC_PWM_EFFECT, index++,
                                (uint8_t)CONFIG_TOPIC_EFFECT,
                                ResolvePwmEffectMode(n_pwm_effect["effect"])));
            m_pRS485Comm->SendConfigEvent(
                new ConfigEvent(n_pwmOutput["board"].as<uint8_t>(),
                                (uint8_t)CONFIG_TOPIC_PWM_EFFECT, index++,
                                (uint8_t)CONFIG_TOPIC_FREQUENCY,
                                n_pwm_effect["frequency"].as<uint32_t>()));
            m_pRS485Comm->SendConfigEvent(
                new ConfigEvent(n_pwmOutput["board"].as<uint8_t>(),
                                (uint8_t)CONFIG_TOPIC_PWM_EFFECT, index++,
                                (uint8_t)CONFIG_TOPIC_MAX_INTENSITY,
                                n_pwm_effect["maxIntensity"].as<uint32_t>()));
            m_pRS485Comm->SendConfigEvent(
                new ConfigEvent(n_pwmOutput["board"].as<uint8_t>(),
                                (uint8_t)CONFIG_TOPIC_PWM_EFFECT, index++,
                                (uint8_t)CONFIG_TOPIC_MIN_INTENSITY,
                                n_pwm_effect["minIntensity"].as<uint32_t>()));
            m_pRS485Comm->SendConfigEvent(
                new ConfigEvent(n_pwmOutput["board"].as<uint8_t>(),
                                (uint8_t)CONFIG_TOPIC_PWM_EFFECT, index++,
                                (uint8_t)CONFIG_TOPIC_MODE,
                                n_pwm_effect["mode"].as<uint32_t>()));
            m_pRS485Comm->SendConfigEvent(
                new ConfigEvent(n_pwmOutput["board"].as<uint8_t>(),
                                (uint8_t)CONFIG_TOPIC_PWM_EFFECT, index++,
                                (uint8_t)CONFIG_TOPIC_PRIORITY,
                                n_pwm_effect["priority"].as<uint32_t>()));
            m_pRS485Comm->SendConfigEvent(
                new ConfigEvent(n_pwmOutput["board"].as<uint8_t>(),
                                (uint8_t)CONFIG_TOPIC_PWM_EFFECT, index++,
                                (uint8_t)CONFIG_TOPIC_REPEAT,
                                n_pwm_effect["repeat"].as<int16_t>() == -1
                                    ? 255
                                    : (n_pwm_effect["repeat"].as<int16_t>() == -2
                                           ? 254
                                           : n_pwm_effect["repeat"]
                                                 .as<uint32_t>())));

            SendNamedEffectTriggerConfig(
                m_pRS485Comm, n_pwm_effect, CONFIG_TOPIC_PWM_EFFECT,
                n_pwmOutput["board"].as<uint8_t>(),
                n_pwmOutput["port"].as<uint32_t>());
            SendSimpleEffectTriggerConfig(
                m_pRS485Comm, n_pwm_effect, CONFIG_TOPIC_PWM_EFFECT,
                n_pwmOutput["board"].as<uint8_t>(),
                n_pwmOutput["port"].as<uint32_t>(),
                ConfigItemContext(n_pwm_effect, "pwmOutput.effects"));

            if (AbortConfigurationEarly()) {
              return false;
            }
          }
        }

        if (IsGiOutput(n_pwmOutput)) {
          // Neither a coil nor a lamp to whoever lists or tests those.
          continue;
        }

        m_coils.push_back(
            PPUCCoil(n_pwmOutput["board"].as<uint8_t>(),
                     n_pwmOutput["port"].as<uint8_t>(), (uint8_t)type,
                     n_pwmOutput["number"].as<uint16_t>(),
                     n_pwmOutput["description"].as<std::string>(),
                     n_pwmOutput["ballSearch"] &&
                         n_pwmOutput["ballSearch"].as<bool>()));

        if (AbortConfigurationEarly()) {
          return false;
        }
      }
    }

    if (AbortConfigurationEarly()) {
      return false;
    }

    // Send lamp matrix configuration to I/O boards
    if (sendLampMatrix) {
      const uint8_t lampBoard = lampMatrix["board"].as<uint8_t>();
      index = 0;
      m_pRS485Comm->SendConfigEvent(new ConfigEvent(
          lampBoard, (uint8_t)CONFIG_TOPIC_LAMP_MATRIX, index++,
          (uint8_t)CONFIG_TOPIC_NUM_ROWS, lampMatrix["rows"].as<uint8_t>()));

      for (YAML::Node n_lamp : lampMatrix["lamps"]) {
        if (m_debug) {
          // @todo user logger
          printf("Description: %s\n",
                 n_lamp["description"].as<std::string>().c_str());
        }

        index = 0;
        m_pRS485Comm->SendConfigEvent(new ConfigEvent(
            lampBoard, (uint8_t)CONFIG_TOPIC_LAMP_MATRIX, index++,
            (uint8_t)CONFIG_TOPIC_PORT, n_lamp["port"].as<uint32_t>()));
        m_pRS485Comm->SendConfigEvent(new ConfigEvent(
            lampBoard, (uint8_t)CONFIG_TOPIC_LAMP_MATRIX, index++,
            (uint8_t)CONFIG_TOPIC_NUMBER,
            m_pRS485Comm->LampNumberOnBus(n_lamp["number"].as<uint16_t>())));

        m_lamps.push_back(PPUCLamp(lampBoard, n_lamp["port"].as<uint8_t>(),
                                   (uint8_t)LED_TYPE_LAMP,
                                   n_lamp["number"].as<uint16_t>(),
                                   n_lamp["description"].as<std::string>(),
                                   0));

        if (AbortConfigurationEarly()) {
          return false;
        }
      }
    }

    if (AbortConfigurationEarly()) {
      return false;
    }

    // Send LED configuration to I/O boards
    if (HasSequenceItems(ledStripes)) {
      for (YAML::Node n_ledStripe : ledStripes) {
        if (isSkippedBoard(n_ledStripe["board"].as<uint8_t>())) {
          continue;
        }
        index = 0;
        m_pRS485Comm->SendConfigEvent(new ConfigEvent(
            n_ledStripe["board"].as<uint8_t>(),
            (uint8_t)CONFIG_TOPIC_LED_STRING, index++,
            (uint8_t)CONFIG_TOPIC_PORT, n_ledStripe["port"].as<uint32_t>()));
        m_pRS485Comm->SendConfigEvent(new ConfigEvent(
            n_ledStripe["board"].as<uint8_t>(),
            (uint8_t)CONFIG_TOPIC_LED_STRING, index++,
            (uint8_t)CONFIG_TOPIC_TYPE,
            ResolveLedType(n_ledStripe["ledType"].as<std::string>())));
        m_pRS485Comm->SendConfigEvent(
            new ConfigEvent(n_ledStripe["board"].as<uint8_t>(),
                            (uint8_t)CONFIG_TOPIC_LED_STRING, index++,
                            (uint8_t)CONFIG_TOPIC_BRIGHTNESS,
                            n_ledStripe["brightness"].as<uint32_t>()));
        m_pRS485Comm->SendConfigEvent(
            new ConfigEvent(n_ledStripe["board"].as<uint8_t>(),
                            (uint8_t)CONFIG_TOPIC_LED_STRING, index++,
                            (uint8_t)CONFIG_TOPIC_AMOUNT_LEDS,
                            n_ledStripe["amount"].as<uint32_t>()));
        m_pRS485Comm->SendConfigEvent(
            new ConfigEvent(n_ledStripe["board"].as<uint8_t>(),
                            (uint8_t)CONFIG_TOPIC_LED_STRING, index++,
                            (uint8_t)CONFIG_TOPIC_AFTER_GLOW,
                            n_ledStripe["afterGlow"].as<uint32_t>()));
        m_pRS485Comm->SendConfigEvent(
            new ConfigEvent(n_ledStripe["board"].as<uint8_t>(),
                            (uint8_t)CONFIG_TOPIC_LED_STRING, index++,
                            (uint8_t)CONFIG_TOPIC_LIGHT_UP,
                            n_ledStripe["lightUp"].as<uint32_t>()));

        const YAML::Node& segments = n_ledStripe["segments"];
        if (HasSequenceItems(segments)) {
          for (YAML::Node n_segment : segments) {
            m_pRS485Comm->SendConfigEvent(
                new ConfigEvent(n_ledStripe["board"].as<uint8_t>(),
                                (uint8_t)CONFIG_TOPIC_LED_SEGMENT, index++,
                                (uint8_t)CONFIG_TOPIC_PORT,
                                n_ledStripe["port"].as<uint32_t>()));
            m_pRS485Comm->SendConfigEvent(
                new ConfigEvent(n_ledStripe["board"].as<uint8_t>(),
                                (uint8_t)CONFIG_TOPIC_LED_SEGMENT, index++,
                                (uint8_t)CONFIG_TOPIC_NUMBER,
                                n_segment["number"].as<uint32_t>()));
            m_pRS485Comm->SendConfigEvent(new ConfigEvent(
                n_ledStripe["board"].as<uint8_t>(),
                (uint8_t)CONFIG_TOPIC_LED_SEGMENT, index++,
                (uint8_t)CONFIG_TOPIC_FROM, n_segment["from"].as<uint32_t>()));
            m_pRS485Comm->SendConfigEvent(new ConfigEvent(
                n_ledStripe["board"].as<uint8_t>(),
                (uint8_t)CONFIG_TOPIC_LED_SEGMENT, index++,
                (uint8_t)CONFIG_TOPIC_TO, n_segment["to"].as<uint32_t>()));

            if (AbortConfigurationEarly()) {
              return false;
            }
          }
        }

        const YAML::Node& led_effects = n_ledStripe["effects"];
        if (HasSequenceItems(led_effects)) {
          for (YAML::Node n_led_effect : led_effects) {
            index = 0;
            m_pRS485Comm->SendConfigEvent(
                new ConfigEvent(n_ledStripe["board"].as<uint8_t>(),
                                (uint8_t)CONFIG_TOPIC_LED_EFFECT, index++,
                                (uint8_t)CONFIG_TOPIC_PORT,
                                n_ledStripe["port"].as<uint32_t>()));
            m_pRS485Comm->SendConfigEvent(
                new ConfigEvent(n_ledStripe["board"].as<uint8_t>(),
                                (uint8_t)CONFIG_TOPIC_LED_EFFECT, index++,
                                (uint8_t)CONFIG_TOPIC_LED_SEGMENT,
                                n_led_effect["segment"].as<uint32_t>()));
            const std::string effectContext =
                ConfigItemContext(n_led_effect, "ledStripes.effects");
            const std::array<uint32_t, 3> colors =
                BuildLedEffectColors(n_led_effect, effectContext);
            m_pRS485Comm->SendConfigEvent(
                new ConfigEvent(n_ledStripe["board"].as<uint8_t>(),
                                (uint8_t)CONFIG_TOPIC_LED_EFFECT, index++,
                                (uint8_t)CONFIG_TOPIC_COLOR, colors[0]));
            m_pRS485Comm->SendConfigEvent(
                new ConfigEvent(n_ledStripe["board"].as<uint8_t>(),
                                (uint8_t)CONFIG_TOPIC_LED_EFFECT, index++,
                                (uint8_t)CONFIG_TOPIC_COLOR_2, colors[1]));
            m_pRS485Comm->SendConfigEvent(
                new ConfigEvent(n_ledStripe["board"].as<uint8_t>(),
                                (uint8_t)CONFIG_TOPIC_LED_EFFECT, index++,
                                (uint8_t)CONFIG_TOPIC_COLOR_3, colors[2]));
            m_pRS485Comm->SendConfigEvent(
                new ConfigEvent(n_ledStripe["board"].as<uint8_t>(),
                                (uint8_t)CONFIG_TOPIC_LED_EFFECT, index++,
                                (uint8_t)CONFIG_TOPIC_DURATION,
                                n_led_effect["duration"].as<uint32_t>()));
            m_pRS485Comm->SendConfigEvent(
                new ConfigEvent(n_ledStripe["board"].as<uint8_t>(),
                                (uint8_t)CONFIG_TOPIC_LED_EFFECT, index++,
                                (uint8_t)CONFIG_TOPIC_EFFECT,
                                ResolveLedEffectMode(n_led_effect["effect"])));
            m_pRS485Comm->SendConfigEvent(
                new ConfigEvent(n_ledStripe["board"].as<uint8_t>(),
                                (uint8_t)CONFIG_TOPIC_LED_EFFECT, index++,
                                (uint8_t)CONFIG_TOPIC_REVERSE,
                                n_led_effect["reverse"].as<uint32_t>()));
            m_pRS485Comm->SendConfigEvent(
                new ConfigEvent(n_ledStripe["board"].as<uint8_t>(),
                                (uint8_t)CONFIG_TOPIC_LED_EFFECT, index++,
                                (uint8_t)CONFIG_TOPIC_SPEED,
                                n_led_effect["speed"].as<uint32_t>()));
            m_pRS485Comm->SendConfigEvent(
                new ConfigEvent(n_ledStripe["board"].as<uint8_t>(),
                                (uint8_t)CONFIG_TOPIC_LED_EFFECT, index++,
                                (uint8_t)CONFIG_TOPIC_MODE,
                                n_led_effect["mode"].as<uint32_t>()));
            m_pRS485Comm->SendConfigEvent(
                new ConfigEvent(n_ledStripe["board"].as<uint8_t>(),
                                (uint8_t)CONFIG_TOPIC_LED_EFFECT, index++,
                                (uint8_t)CONFIG_TOPIC_PRIORITY,
                                n_led_effect["priority"].as<uint32_t>()));
            m_pRS485Comm->SendConfigEvent(new ConfigEvent(
                n_ledStripe["board"].as<uint8_t>(),
                (uint8_t)CONFIG_TOPIC_LED_EFFECT, index++,
                (uint8_t)CONFIG_TOPIC_OPTIONS,
                BuildWs2812FxOptions(n_led_effect)));
            m_pRS485Comm->SendConfigEvent(
                new ConfigEvent(n_ledStripe["board"].as<uint8_t>(),
                                (uint8_t)CONFIG_TOPIC_LED_EFFECT, index++,
                                (uint8_t)CONFIG_TOPIC_REPEAT,
                                n_led_effect["repeat"].as<int16_t>() == -1
                                    ? 255
                                    : (n_led_effect["repeat"].as<int16_t>() == -2
                                           ? 254
                                           : n_led_effect["repeat"]
                                                 .as<uint32_t>())));

            SendNamedEffectTriggerConfig(
                m_pRS485Comm, n_led_effect, CONFIG_TOPIC_LED_EFFECT,
                n_ledStripe["board"].as<uint8_t>(),
                n_ledStripe["port"].as<uint32_t>());
            SendSimpleEffectTriggerConfig(
                m_pRS485Comm, n_led_effect, CONFIG_TOPIC_LED_EFFECT,
                n_ledStripe["board"].as<uint8_t>(),
                n_ledStripe["port"].as<uint32_t>(),
                ConfigItemContext(n_led_effect, "ledStripes.effects"));

            if (AbortConfigurationEarly()) {
              return false;
            }
          }
        }

        SendLedConfigBlock(n_ledStripe["lamps"], LED_TYPE_LAMP,
                           n_ledStripe["board"].as<uint8_t>(),
                           n_ledStripe["port"].as<uint32_t>());
        SendLedConfigBlock(n_ledStripe["flashers"], LED_TYPE_FLASHER,
                           n_ledStripe["board"].as<uint8_t>(),
                           n_ledStripe["port"].as<uint32_t>());
        SendLedConfigBlock(n_ledStripe["gi"], LED_TYPE_GI,
                           n_ledStripe["board"].as<uint8_t>(),
                           n_ledStripe["port"].as<uint32_t>());

        if (AbortConfigurationEarly()) {
          return false;
        }
      }
    }

    if (AbortConfigurationEarly()) {
      return false;
    }

    if (m_pRS485Comm->HadConfigurationFailure()) {
      return false;
    }

    m_pRS485Comm->FinalizeConfiguredBoardPresence();

    // Slow boards first. The token ring is a linked list configured onto the
    // boards, so the host can enter it late but not skip a board in the
    // middle; putting them at the front is what makes them skippable at all.
    //
    // Then the boards marked firstInChain, then the rest. A board's switches
    // reach the host the moment its reply is read, but a coil the ROM fires in
    // answer can only leave with the next output frame, which is sent once the
    // whole chain has answered. A board that answers first gives the ROM the
    // rest of the chain to decide, so its answer usually catches that frame.
    // Answering last, it always misses it and waits a whole extra pass: an
    // opto in front of a diverter is the case this exists for.
    //
    // Within each group the order is left as configured.
    const uint8_t slowSwitchBoardCount =
        static_cast<uint8_t>(slowSwitchBoards.size());
    slowSwitchBoards.insert(slowSwitchBoards.end(), firstSwitchBoards.begin(),
                            firstSwitchBoards.end());
    slowSwitchBoards.insert(slowSwitchBoards.end(), switchBoards.begin(),
                            switchBoards.end());
    switchBoards.swap(slowSwitchBoards);
    if (slowSwitchBoardCount > 0 && m_debug) {
      printf("PPUC: %u of %u polled board(s) carry only slow switches\n",
             (unsigned)slowSwitchBoardCount, (unsigned)switchBoards.size());
    }
    if (m_debug) {
      printf("PPUC: switch chain order:");
      for (const uint8_t board : switchBoards) {
        printf(" %u", (unsigned)board);
      }
      printf("\n");
    }
    m_pRS485Comm->SetActiveSwitchBoards(switchBoards, slowSwitchBoardCount);

    // Configure token-ring handoff across the full logical switch-board
    // order, including virtualized boards. The host synthesizes replies for
    // virtualized boards when the chain reaches their token.
    for (size_t i = 0; i < switchBoards.size(); ++i) {
      const uint8_t current = switchBoards[i];
      if (!m_pRS485Comm->IsBoardPresent(current)) {
        continue;
      }

      const uint8_t next = (i + 1 < switchBoards.size())
                               ? switchBoards[i + 1]
                               : ppuc::v2::kNoBoard;
      m_pRS485Comm->SendConfigEvent(new ConfigEvent(
          current, (uint8_t)CONFIG_TOPIC_SWITCH_CHAIN, 0,
          (uint8_t)CONFIG_TOPIC_NEXT_BOARD, next));
      m_pRS485Comm->SendConfigEvent(new ConfigEvent(
          current, (uint8_t)CONFIG_TOPIC_SWITCH_CHAIN, 1,
          (uint8_t)CONFIG_TOPIC_SWITCH_REPLY_DELAY_US, m_switchReplyDelayUs));
      // Firmware before 0.4.2 ignores the key and keeps its own 100.
      m_pRS485Comm->SendConfigEvent(new ConfigEvent(
          current, (uint8_t)CONFIG_TOPIC_SWITCH_CHAIN, 2,
          (uint8_t)CONFIG_TOPIC_SWITCH_IDLE_REFRESH, m_switchIdleRefreshPolls));
    }

    if (AbortConfigurationEarly()) {
      return false;
    }

    if (m_pRS485Comm->HadConfigurationFailure()) {
      return false;
    }

    // Start the V2 runtime only after all board-local config was applied.
    if (!m_pRS485Comm->SendSetupFrame()) {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    if (!m_pRS485Comm->SendMappingFrames()) {
      return false;
    }

    // Wait before continuing.
    std::this_thread::sleep_for(std::chrono::milliseconds(1000));

    // Turn on the GI for non WPC platforms.
    if (PLATFORM_WPC != m_platform) {
      SetGIState(/* string */ 1, /* full brightness */ 8);
    }

    m_pRS485Comm->Run();
    return true;
  };

  bool startupAttemptHadException = false;
  auto runStartupAttempt = [&startupAttempt,
                            &startupAttemptHadException]() -> bool {
    try {
      return startupAttempt();
    } catch (const YAML::Exception& e) {
      startupAttemptHadException = true;
      printf("PPUC: invalid YAML configuration at %s: %s\n",
             FormatYamlLocation(e.mark).c_str(), e.what());
      return false;
    } catch (const std::exception& e) {
      startupAttemptHadException = true;
      printf("PPUC: %s\n", e.what());
      return false;
    }
  };

  // Both paths below have waited for the boards to boot by the time they call
  // this, and none of them is configured yet.
  auto runBeforeConfigurationHook = [this]() -> bool {
    if (!m_beforeConfigurationHook || m_beforeConfigurationHook()) {
      return true;
    }
    m_stoppedBeforeConfiguration = true;
    return false;
  };

  // Before anything restarts the boards. A board that restarted in the last
  // game still knows why, and a hard reset would replace that with "reset by
  // the host". When it happened the bus was usually too disturbed to ask;
  // ppuc starting again a few seconds later is the first chance.
  LogBoardLastStarts();

  if (m_forceHardReset) {
    printf("PPUC: starting board configuration using forced hard reset.\n");
    if (!m_pRS485Comm->ResetBoards()) {
      printf("PPUC: forced hard reset could not be started; startup aborted.\n");
      return false;
    }
    if (!runBeforeConfigurationHook()) {
      return false;
    }
    if (runStartupAttempt()) {
      return true;
    }
    if (startupAttemptHadException) {
      return false;
    }
    const std::vector<uint8_t> missingBoards =
        m_pRS485Comm->GetMissingConfiguredBoards();
    printf("PPUC: forced hard reset startup still failed; startup aborted.\n");
    if (missingBoards.empty()) {
      printf(
          "PPUC: one or more boards still did not acknowledge configuration.\n");
    } else {
      printf("PPUC: boards without config ACK:");
      for (const uint8_t board : missingBoards) {
        printf(" %u", board);
      }
      printf("\n");
    }
    printf(
        "PPUC: press the reset button on these boards or power cycle the machine.\n");
    printf(
        "PPUC: if this is intentional, start again with --skip-boards for the missing boards.\n");
    return false;
  }

  printf("PPUC: starting board configuration using soft restart.\n");
  if (!m_pRS485Comm->RestartBoards()) {
    printf("PPUC: soft restart could not be started; startup aborted.\n");
    return false;
  }
  if (!runBeforeConfigurationHook()) {
    return false;
  }
  if (runStartupAttempt()) {
    return true;
  }
  if (startupAttemptHadException) {
    return false;
  }

  const std::vector<uint8_t> missingBoards =
      m_pRS485Comm->GetMissingConfiguredBoards();
  printf("PPUC: soft restart startup failed; startup aborted.\n");
  if (missingBoards.empty()) {
    printf("PPUC: one or more boards still did not acknowledge configuration.\n");
  } else {
    printf("PPUC: boards without config ACK:");
    for (const uint8_t board : missingBoards) {
      printf(" %u", board);
    }
    printf("\n");
  }
  printf("PPUC: press the reset button on these boards or power cycle the machine.\n");
  printf("PPUC: if you want to force a board reboot first, start again with --hard-reset.\n");
  printf("PPUC: if this is intentional, start again with --skip-boards for the missing boards.\n");
  return false;
}

void PPUC::SetSolenoidState(int number, int state) {
  uint16_t solNo = number;
  uint8_t solState = state == 0 ? 0 : 1;
  m_pRS485Comm->QueueEvent(new Event(EVENT_SOURCE_SOLENOID, solNo, solState));
}

std::vector<uint16_t> PPUC::GetRomSpeedCoils() const {
  // From the configuration, not m_coils: that is only filled by Connect().
  std::vector<uint16_t> coils;
  const YAML::Node& outputs = m_ppucConfig["pwmOutput"];
  if (HasSequenceItems(outputs)) {
    for (const YAML::Node& output : outputs) {
      if (output["romSpeed"] && output["romSpeed"].as<bool>()) {
        coils.push_back(output["number"].as<uint16_t>());
      }
    }
  }
  return coils;
}

#ifndef PPUC_LIBRARY_SHA
#define PPUC_LIBRARY_SHA "unknown"
#endif

const char* PPUC::GetLibraryVersion() { return PPUC_VERSION; }

const char* PPUC::ResetCauseName(uint8_t resetCause) {
  return ppuc::v2::ResetCauseName(resetCause);
}

const char* PPUC::GetLibraryCommit() { return PPUC_LIBRARY_SHA; }

bool PPUC::IsBoardFlipperCoil(uint16_t number) const {
  for (uint16_t coil : m_boardFlipperCoils) {
    if (coil == number) {
      return true;
    }
  }
  return false;
}

void PPUC::SetFlippersEnabled(bool enabled) {
  if (!UsesBoardFlippers() || m_disableFastFlipForTests) {
    return;
  }
  m_pRS485Comm->SetFlippersEnabled(enabled);
}

void PPUC::SetCoilPowerScale(int number, uint8_t scale) {
  m_pRS485Comm->QueueEvent(
      new Event(EVENT_SOURCE_POWER_SCALE, (uint16_t)number, scale));
}

void PPUC::SetLampState(int number, int state) {
  SetLampLevel(number, state == 0 ? 0 : 255);
}

void PPUC::SetLampLevel(int number, int level) {
  uint16_t lampNo = number;
  uint8_t lampState = level == 0 ? 0 : 1;
  m_pCpuLeds->HandleEvent(EVENT_SOURCE_LIGHT, lampNo, lampState);
  m_pRS485Comm->QueueEvent(new Event(EVENT_SOURCE_LIGHT, lampNo, lampState));

  std::lock_guard<std::mutex> lock(m_lampMixerMutex);
  if (m_pLampMixer->Has(lampNo)) {
    m_pLampMixer->SetLevel(lampNo,
                           static_cast<uint8_t>(std::clamp(level, 0, 255)));
    SendMixedLampsLocked();
  }
}

std::set<uint16_t> PPUC::GetMixedLamps() const {
  std::lock_guard<std::mutex> lock(m_lampMixerMutex);
  return m_pLampMixer->LampNumbers();
}

void PPUC::BeginLamps() {
  std::lock_guard<std::mutex> lock(m_lampMixerMutex);
  ++m_lampBatches;
}

void PPUC::EndLamps() {
  std::lock_guard<std::mutex> lock(m_lampMixerMutex);
  if (m_lampBatches > 0) {
    --m_lampBatches;
  }
  SendMixedLampsLocked();
}

void PPUC::SendMixedLampsLocked() {
  if (m_lampBatches > 0) {
    return;
  }
  for (const ppuc::LampMixer::Change& change : m_pLampMixer->TakeChanges()) {
    // The color first: the run loop sends it ahead of the frame that lights
    // the lamp. Off never waits for a color, a shot that no longer counts
    // must not stay lit.
    if (change.colorChanged) {
      ppuc::v2::LampColor color;
      color.lamp = change.number;
      color.configured = change.rgb == 0xFFFFFF;
      color.rgb = color.configured ? 0 : change.rgb;
      m_pRS485Comm->SetLampColor(color);
    }
    if (change.onChanged) {
      m_pRS485Comm->SetLampDark(change.number, !change.on);
      m_pRS485Comm->QueueEvent(new Event(EVENT_SOURCE_LIGHT, change.number,
                                         change.on ? 1 : 0));
    }
  }
}

void PPUC::SetGIState(int string, int brightness) {
  if (string < 1 || string > ppuc::v2::kGiStrings) {
    return;
  }

  uint8_t giBrightness = 0;
  if (brightness > 0) {
    giBrightness = static_cast<uint8_t>(brightness);
  }
  m_pRS485Comm->QueueEvent(new Event(
      EVENT_SOURCE_GI, static_cast<uint16_t>(string),
      ppuc::v2::ClampGiLevel(giBrightness)));
  for (const uint16_t lamp : m_giOutputLamps[string - 1]) {
    m_pRS485Comm->QueueEvent(
        new Event(EVENT_SOURCE_LIGHT, lamp, giBrightness > 0 ? 1 : 0));
  }
}

static_assert(+PPUC_GI_EFFECT_DEFAULT == +ppuc::v2::kGiEffectDefault &&
                  +PPUC_GI_EFFECT_STATIC == +ppuc::v2::kGiEffectStatic &&
                  +PPUC_GI_EFFECT_CYCLE == +ppuc::v2::kGiEffectCycle &&
                  +PPUC_GI_EFFECT_FADE == +ppuc::v2::kGiEffectFade,
              "PPUCGiEffect must match the wire values");

int PPUC::GiEffectFromName(const std::string& name) {
  if (name == "default") return PPUC_GI_EFFECT_DEFAULT;
  if (name == "static") return PPUC_GI_EFFECT_STATIC;
  if (name == "cycle") return PPUC_GI_EFFECT_CYCLE;
  if (name == "fade") return PPUC_GI_EFFECT_FADE;
  return -1;
}

const std::set<uint32_t>& PPUC::GetConfiguredGiColors(int string) const {
  static const std::set<uint32_t> kNone;
  if (string < 1 || string > ppuc::v2::kGiStrings) {
    return kNone;
  }
  return m_configuredGiColors[string - 1];
}

bool PPUC::ResolveGiColorProgram(int string,
                                 const std::vector<uint32_t>& colors,
                                 uint8_t effect, uint16_t periodMs,
                                 PPUCGiProgram& out) const {
  if (string < 1 || string > ppuc::v2::kGiStrings ||
      effect > PPUC_GI_EFFECT_FADE) {
    return false;
  }
  out = PPUCGiProgram();
  out.string = static_cast<uint8_t>(string);
  for (uint32_t color : colors) {
    if (out.colors.size() == ppuc::v2::kGiProgramMaxColors) {
      break;
    }
    out.colors.push_back(color & 0xFFFFFF);
  }
  out.effect = effect;
  out.periodMs = periodMs;

  // One color, or no time to spend on each, is just that color.
  if (out.effect != PPUC_GI_EFFECT_DEFAULT &&
      (out.colors.size() == 1 || out.periodMs == 0)) {
    out.effect = PPUC_GI_EFFECT_STATIC;
  }
  if (out.effect == PPUC_GI_EFFECT_STATIC) {
    out.colors.resize(std::min<size_t>(out.colors.size(), 1));
    out.periodMs = 0;
    // A game asks for the configured color when no colored mode runs: that
    // is the default, which puts back each LED's own color.
    if (!out.colors.empty() &&
        GetConfiguredGiColors(string).count(out.colors[0]) > 0) {
      out.colors.clear();
    }
  }
  if (out.colors.empty()) {
    out.effect = PPUC_GI_EFFECT_DEFAULT;
  }
  if (out.effect == PPUC_GI_EFFECT_DEFAULT) {
    out.colors.clear();
    out.periodMs = 0;
  }
  return true;
}

bool PPUC::SetGiColorProgram(int string, const std::vector<uint32_t>& colors,
                             uint8_t effect, uint16_t periodMs) {
  PPUCGiProgram resolved;
  if (!ResolveGiColorProgram(string, colors, effect, periodMs, resolved)) {
    return false;
  }
  if (!m_pRS485Comm->GiProgramsSupported()) {
    if (!m_giProgramsRefusedLogged) {
      m_giProgramsRefusedLogged = true;
      printf(
          "PPUC: GI color programs need io-boards firmware 0.5.9 on every "
          "board; the GI keeps its configured colors\n");
    }
    return false;
  }
  ppuc::v2::GiProgram program;
  program.string = resolved.string;
  program.effect = resolved.effect;
  program.periodMs = resolved.periodMs;
  program.colorCount = static_cast<uint8_t>(resolved.colors.size());
  for (size_t i = 0; i < resolved.colors.size(); ++i) {
    program.colors[i] = resolved.colors[i];
  }
  m_pRS485Comm->SetGiProgram(program);
  return true;
}

const std::set<uint32_t>& PPUC::GetConfiguredLampColors(int lamp) const {
  static const std::set<uint32_t> kNone;
  if (lamp < 1 || lamp > 0xFFFF) {
    return kNone;
  }
  auto it = m_configuredLampColors.find(static_cast<uint16_t>(lamp));
  return it == m_configuredLampColors.end() ? kNone : it->second;
}

bool PPUC::SetLampColor(int lamp, uint32_t rgb) {
  const std::set<uint32_t>& configured = GetConfiguredLampColors(lamp);
  if (configured.empty()) {
    return false;
  }
  if (!m_pRS485Comm->LampColorsSupported()) {
    if (!m_lampColorsRefusedLogged) {
      m_lampColorsRefusedLogged = true;
      printf(
          "PPUC: lamp colors need io-boards firmware 0.5.11 on every board; "
          "the lamps keep their configured colors\n");
    }
    return false;
  }
  ppuc::v2::LampColor color;
  color.lamp = static_cast<uint16_t>(lamp);
  rgb &= 0xFFFFFF;
  // What every LED of the lamp shows anyway is no color of its own.
  color.configured = configured.size() == 1 && configured.count(rgb) > 0;
  color.rgb = color.configured ? 0 : rgb;
  m_pRS485Comm->SetLampColor(color);
  return true;
}

bool PPUC::ResetLampColor(int lamp) {
  if (GetConfiguredLampColors(lamp).empty()) {
    return false;
  }
  ppuc::v2::LampColor color;
  color.lamp = static_cast<uint16_t>(lamp);
  m_pRS485Comm->SetLampColor(color);
  return true;
}

bool PPUC::GetLampColor(int lamp, uint32_t& rgb) const {
  if (GetConfiguredLampColors(lamp).empty()) {
    return false;
  }
  const ppuc::v2::LampColor color =
      m_pRS485Comm->GetLampColor(static_cast<uint16_t>(lamp));
  rgb = color.rgb;
  return !color.configured;
}

void PPUC::SetSwitchState(int number, int state) {
  m_pRS485Comm->SetVirtualSwitchState(static_cast<uint16_t>(number),
                                      state == 0 ? 0 : 1);
}

bool PPUC::IsSwitchClosed(int number) {
  return m_pRS485Comm->IsSwitchClosed(static_cast<uint16_t>(number));
}

void PPUC::RequestSwitchRefresh() { m_pRS485Comm->RequestSwitchRefresh(); }

void PPUC::SetSwitchRefreshIdleMs(uint32_t idleMs) {
  m_switchRefreshIdleMs = idleMs;
  m_pRS485Comm->SetSwitchRefreshIdleMs(idleMs);
}

void PPUC::TriggerEvent(uint8_t source, int number, int value) {
  if (source == EVENT_SOURCE_EFFECT) {
    m_pCpuLeds->HandleEvent(source, static_cast<uint16_t>(number),
                            static_cast<uint8_t>(value));
  } else if (source == EVENT_SOURCE_LIGHT) {
    SetLampState(number, value);
    return;
  }
  m_pRS485Comm->QueueEvent(new Event(source, static_cast<uint16_t>(number),
                                     static_cast<uint8_t>(value)));
}

bool PPUC::IsSwitchVirtualized(int number) {
  return m_pRS485Comm->IsSwitchVirtualized(static_cast<uint16_t>(number));
}

std::set<uint8_t> PPUC::BoardsOnTheBus() const {
  // The configured boards that answer on the bus: not the skipped ones, and
  // not those declared `virtual: true`, which the host plays and nothing on
  // the bus answers for. The admin queries ask only these, so a host-owned
  // board is not reported as one that did not answer.
  std::set<uint8_t> boards;
  const YAML::Node& configured = m_ppucConfig["boards"];
  if (!HasSequenceItems(configured)) {
    return boards;
  }
  for (YAML::Node board : configured) {
    const uint8_t number = board["number"].as<uint8_t>();
    const bool hostOwned = board["virtual"] && board["virtual"].as<bool>();
    if (!hostOwned && m_skippedBoards.find(number) == m_skippedBoards.end()) {
      boards.insert(number);
    }
  }
  return boards;
}

bool PPUC::IsBoardVirtualized(uint8_t board) {
  return m_pRS485Comm->IsBoardVirtualized(board);
}

PPUCSwitchState* PPUC::GetNextSwitchState() {
  return m_pRS485Comm->GetNextSwitchState();
}

PPUCBusHealth PPUC::GetBusHealth() { return m_pRS485Comm->GetBusHealth(); }

std::vector<std::string> PPUC::GetRecentAnomalies() {
  return m_pRS485Comm->GetRecentAnomalies();
}

PPUCFirmwareUpdateResult PPUC::UpdateBoardFirmware(
    uint8_t board, uint8_t imageBoardType, const uint8_t* image,
    size_t imageBytes, PPUC_FirmwareProgressCallback progress,
    void* progressUserData) {
  return m_pRS485Comm->UpdateBoardFirmware(board, imageBoardType, image,
                                           imageBytes, progress,
                                           progressUserData);
}

void PPUC::LogBoardLastStarts() {
  m_pRS485Comm->SettleBusBeforeAdmin();
  for (uint8_t board : BoardsOnTheBus()) {
    // Short: a board that is not there must not hold up the start.
    const PPUCBoardStats stats = m_pRS485Comm->QueryBoardStats(board, 100);
    if (!stats.responded) {
      printf("PPUC: board %u did not say why it last started\n", board);
      continue;
    }
    // rxFrames says how long ago, roughly: a board that came back during the
    // last run has seen a fraction of what the others have.
    printf("PPUC: board %u last started: %s (rxFrames=%u rxCrcFail=%u)\n",
           board, ResetCauseName(stats.resetCause), stats.rxFrames,
           stats.rxCrcFail);
  }
}

std::vector<PPUCBoardStats> PPUC::QueryBoardStats(bool settleBus) {
  if (settleBus) {
    m_pRS485Comm->SettleBusBeforeAdmin();
  }
  std::vector<PPUCBoardStats> stats;

  const std::set<uint8_t> boards = BoardsOnTheBus();

  for (uint8_t board : boards) {
    stats.push_back(m_pRS485Comm->QueryBoardStats(board));
  }
  return stats;
}

std::vector<PPUCBoardDiagnostics> PPUC::QueryBoardDiagnostics(bool settleBus) {
  if (settleBus) {
    m_pRS485Comm->SettleBusBeforeAdmin();
  }
  std::vector<PPUCBoardDiagnostics> diagnostics;
  for (uint8_t board : BoardsOnTheBus()) {
    diagnostics.push_back(m_pRS485Comm->QueryBoardDiagnostics(board));
  }
  return diagnostics;
}

const char* PPUC::DiagnosticsFieldName(uint8_t field) {
  return ppuc::v2::DiagnosticsFieldName(field);
}

std::vector<PPUCBoardVersion> PPUC::QueryBoardVersions(uint32_t waitForBoardsMs) {
  m_pRS485Comm->SettleBusBeforeAdmin();

  const std::set<uint8_t> boards = BoardsOnTheBus();

  // Keyed by board so a board that answers in a later round keeps its place.
  std::map<uint8_t, PPUCBoardVersion> answers;
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(waitForBoardsMs);
  while (true) {
    bool allAnswered = true;
    for (uint8_t board : boards) {
      auto it = answers.find(board);
      if (it != answers.end() && it->second.responded) {
        continue;
      }
      answers[board] = m_pRS485Comm->QueryBoardVersion(board);
      if (!answers[board].responded) {
        allAnswered = false;
      }
    }
    if (allAnswered || std::chrono::steady_clock::now() >= deadline) {
      break;
    }
    // A board still booting is silent; give it a moment rather than spending
    // the whole wait hammering the bus.
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
  }

  std::vector<PPUCBoardVersion> versions;
  versions.reserve(answers.size());
  // A board on firmware before 0.5.9 does not know the GI program command and
  // resyncs its parser on every one, which it reports in its switch replies.
  // One such board is enough to keep them off the bus. A board that did not
  // answer cannot say, and does not count.
  bool giProgramsSupported = true;
  // The same for a lamp color, since 0.5.11.
  bool lampColorsSupported = true;
  for (uint8_t board : boards) {
    versions.push_back(answers[board]);
    const PPUCBoardVersion& v = answers[board];
    if (v.responded && v.FirmwareOrdinal() < kGiProgramFirmwareOrdinal) {
      giProgramsSupported = false;
    }
    if (v.responded && v.FirmwareOrdinal() < kLampColorFirmwareOrdinal) {
      lampColorsSupported = false;
    }
    if (v.responded) {
      m_boardFirmware[board] = v.FirmwareOrdinal();
    }
    if (v.responded && v.FirmwareOrdinal() < kRgbLampsFirmwareOrdinal &&
        m_rgbLampBoards.count(board) > 0 &&
        m_rgbLampsRefusedLogged.insert(board).second) {
      printf(
          "PPUC: board %u needs io-boards firmware 0.5.16 for its LEDs that "
          "follow three lamps (red, green, blue); they stay dark until it is "
          "updated\n",
          static_cast<unsigned>(board));
    }
  }
  if (!lampColorsSupported && !GetMixedLamps().empty() &&
      !m_mixColorsRefusedLogged) {
    m_mixColorsRefusedLogged = true;
    printf(
        "PPUC: LEDs with mixColors need io-boards firmware 0.5.11 on every "
        "board; they are white until it is updated\n");
  }
  m_pRS485Comm->SetGiProgramsSupported(giProgramsSupported);
  m_pRS485Comm->SetLampColorsSupported(lampColorsSupported);
  return versions;
}

uint32_t PPUC::GetCleanSwitchReplyChainCount() {
  return m_pRS485Comm->GetCleanSwitchReplyChainCount();
}

void PPUC::StartUpdates() {
  if (PLATFORM_WPC != m_platform) {
    // Older systems such as System 6 do not provide useful GI updates through
    // PinMAME, so reassert the single default GI string when runtime output
    // starts.
    SetGIState(/* string */ 1, /* full brightness */ 8);
  }
  m_pRS485Comm->QueueEvent(new Event(EVENT_RUN, 1, 1));
}

void PPUC::StopUpdates() {
  m_pRS485Comm->QueueEvent(new Event(EVENT_RUN, 1, 0));
}

std::vector<PPUCCoil> PPUC::GetCoils() {
  std::sort(
      m_coils.begin(), m_coils.end(),
      [](const PPUCCoil& a, const PPUCCoil& b) { return a.number < b.number; });

  return m_coils;
}

std::vector<PPUCLamp> PPUC::GetLamps() {
  std::sort(
      m_lamps.begin(), m_lamps.end(),
      [](const PPUCLamp& a, const PPUCLamp& b) { return a.number < b.number; });

  return m_lamps;
}

std::vector<PPUCSwitch> PPUC::GetSwitches() {
  std::sort(m_switches.begin(), m_switches.end(),
            [](const PPUCSwitch& a, const PPUCSwitch& b) {
              return a.number < b.number;
            });

  return m_switches;
}

std::unordered_map<std::string, std::vector<uint16_t>> PPUC::GetSwitchGroups() {
  return m_switchGroups;
}

const std::vector<PPUCCoilGiMapping>& PPUC::GetCoilGiMappings() const {
  return m_coilGiMappings;
}

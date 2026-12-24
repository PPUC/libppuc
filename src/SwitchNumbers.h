#pragma once

// Switch numbers as the VPX scripts write them (sam.vbs, s6.vbs ...).
//
// PinMAME numbers what a machine has beside its switch matrix 0 and below: a
// SAM's coin door buttons are -3 to 0, its tilt -7. The bus knows 0 to 255, so
// they fold into the top of that range: 240 is PinMAME's 0, 241 its -1, 247
// its -7. ppuc folds them back (its SwitchNumbers.h).

namespace ppuc {

constexpr int kPinmameZeroSwitch = 240;
constexpr int kLowestPinmameSwitch = -15;  // 255

constexpr bool IsPinmameCabinetSwitch(int number) {
  return number <= 0 && number >= kLowestPinmameSwitch;
}

constexpr int FromPinmameSwitch(int number) {
  return kPinmameZeroSwitch - number;
}

}  // namespace ppuc

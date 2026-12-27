#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <set>

// Lamp numbers on the bus.
//
// PinMAME numbers the LEDs beside a SAM's lamp matrix from 81 up, on a Star
// Trek LE up to 339. The boards keep a lamp's number in one byte. A lamp above
// 255 therefore gets a number on the bus that no other lamp of the game has;
// every lamp up to 255 keeps its own. Only what goes to a board is translated:
// the YAML, the public API, the logs and the rules keep PinMAME's number.

namespace ppuc {

class LampNumbers {
 public:
  static constexpr size_t kMaxLamps = 256;  // v2::kMaxLampBits

  // `strings`: the lamps of LEDs on strings. `drivers`: those on a lamp matrix
  // or an output of their own, where the firmware takes 0 for "no lamp", so
  // they never get it. A lamp may be in both.
  //
  // `zeroIsLamp`: a Gottlieb System 80 or 3 numbers its lamps from 0. On a
  // driver that one needs a number the firmware takes, as one above 255 does.
  //
  // False when they do not fit; the numbers are then as they were.
  bool Assign(const std::set<uint16_t>& strings,
              const std::set<uint16_t>& drivers, bool zeroIsLamp = false) {
    std::set<uint16_t> all = strings;
    all.insert(drivers.begin(), drivers.end());
    if (all.size() > kMaxLamps) return false;

    std::map<uint16_t, uint16_t> moved;
    std::set<uint16_t> given;
    uint16_t next = 1;
    const auto move = [&](uint16_t number, bool zeroAllowed) {
      const bool noNumber = number == 0 && zeroIsLamp && !zeroAllowed;
      if ((number <= 0xFF && !noNumber) || moved.count(number) != 0) {
        return true;
      }
      while (next <= 0xFF && all.count(next) != 0) ++next;
      if (next > 0xFF && (!zeroAllowed || all.count(0) != 0)) return false;
      const uint16_t bus = next <= 0xFF ? next++ : 0;
      moved[number] = bus;
      given.insert(bus);
      return true;
    };
    for (uint16_t number : drivers) {
      if (!move(number, false)) return false;
    }
    for (uint16_t number : strings) {
      if (!move(number, true)) return false;
    }
    m_moved = moved;
    m_given = given;
    return true;
  }

  // The number a board knows the lamp by. An effect may be triggered by a lamp
  // the game has nowhere, which never fires. Where its number went to another
  // lamp it is sent as one that no lamp has on the bus.
  uint16_t OnBus(uint16_t number) const {
    const auto it = m_moved.find(number);
    if (it != m_moved.end()) return it->second;
    return m_given.count(number) != 0 ? static_cast<uint16_t>(number + 0x100)
                                      : number;
  }

  // The lamps above 255 (and a Gottlieb's lamp 0) and their numbers on the bus.
  const std::map<uint16_t, uint16_t>& Moved() const { return m_moved; }

 private:
  std::map<uint16_t, uint16_t> m_moved;
  std::set<uint16_t> m_given;
};

}  // namespace ppuc

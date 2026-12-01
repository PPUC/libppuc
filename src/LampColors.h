#pragma once

#include <cstdint>
#include <map>
#include <set>

#include "io-boards/PPUCProtocolV2.h"

namespace ppuc {

// What the host has told the boards about the color of each lamp's LEDs, and
// which of those still have to go out (io-boards kAdminLampColor).
//
// A color is sent once per change, not repeated: a board keeps it for the
// lamp until it is told otherwise, so bus time is spent only when a rule
// changes an insert's color. A session resync sends every lamp that was given
// a color since the boards were restarted again, because a frame sent while a
// board was out of step was dropped by it. A board that restarted lost its
// whole configuration, and ppuc ends the game then.
//
// TakeDue() hands out one lamp at a time, so the run loop can bound how much a
// burst of color changes holds back the next output frame.
//
// Not thread-safe; RS485Comm holds a mutex around it.
class LampColorTable {
 public:
  // The boards have been restarted: every lamp shows its configured color and
  // nothing is due.
  void Reset() {
    m_colors.clear();
    m_due.clear();
  }

  // True when this changes what the lamp shows, so a frame is due. The same
  // color again is not a change, and nor is the configured color for a lamp
  // that never had another.
  bool Set(const v2::LampColor& color) {
    auto it = m_colors.find(color.lamp);
    if (it == m_colors.end()) {
      if (color.configured) {
        return false;
      }
      m_colors.emplace(color.lamp, color);
    } else {
      if (it->second == color) {
        return false;
      }
      it->second = color;
    }
    m_due.insert(color.lamp);
    return true;
  }

  // Every lamp that has been given a color since the boards were restarted
  // goes out again. After a session resync.
  void MarkSentDue() {
    for (const auto& entry : m_colors) {
      m_due.insert(entry.first);
    }
  }

  bool AnyDue() const { return !m_due.empty(); }

  // The next color to send, lowest lamp first.
  bool TakeDue(v2::LampColor& out) {
    if (m_due.empty()) {
      return false;
    }
    const uint16_t lamp = *m_due.begin();
    m_due.erase(m_due.begin());
    out = m_colors.at(lamp);
    return true;
  }

  // What the lamp shows: the configured color unless it was given another.
  v2::LampColor Get(uint16_t lamp) const {
    auto it = m_colors.find(lamp);
    if (it != m_colors.end()) {
      return it->second;
    }
    v2::LampColor color;
    color.lamp = lamp;
    return color;
  }

 private:
  std::map<uint16_t, v2::LampColor> m_colors;
  std::set<uint16_t> m_due;
};

}  // namespace ppuc

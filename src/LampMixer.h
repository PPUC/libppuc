#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <set>
#include <vector>

// LEDs whose color libppuc mixes from the levels of three lamps.
//
// The ROM of a Stern SAM or SPIKE 1 drives an RGB insert by three lamps with a
// level each. An LED with `mixColors` is one lamp to its board, on or off, and
// the levels become the color of that lamp (io-boards kAdminLampColor).
//
// - How bright it is does not count: the brightest channel is full. So a fade
//   up or down is no change of color and costs nothing on the bus.
// - Each channel has 4 steps. A Star Trek LE's orange, white, turquoise and
//   light blue come out different. A step is only left when the level is
//   clearly in the next one, or an insert at its edge would flicker.

namespace ppuc {

class LampMixer {
 public:
  // Up to this level of 255 the insert is dark. An LED is on or off, so a last
  // glimmer would show it at full brightness.
  static constexpr uint8_t kDarkLevel = 8;
  static constexpr int kTopStep = 3;

  using Lamps = std::array<uint16_t, 3>;  // red, green, blue

  struct Change {
    uint16_t number = 0;  // the lamp the insert is on the bus
    bool onChanged = false;
    bool on = false;
    bool colorChanged = false;
    uint32_t rgb = 0;
  };

  void Clear() {
    m_inserts.clear();
    m_byLamp.clear();
  }

  void Add(uint16_t number, const Lamps& lamps) {
    const size_t index = m_inserts.size();
    m_inserts.push_back({number});
    for (size_t c = 0; c < lamps.size(); ++c) {
      m_byLamp[lamps[c]].push_back({index, c});
    }
  }

  // The boards are restarted: every insert is dark and has no color yet.
  void Reset() {
    for (Insert& insert : m_inserts) insert = Insert{insert.number};
  }

  bool Has(uint16_t lamp) const { return m_byLamp.count(lamp) != 0; }
  std::set<uint16_t> LampNumbers() const {
    std::set<uint16_t> lamps;
    for (const auto& entry : m_byLamp) lamps.insert(entry.first);
    return lamps;
  }

  void SetLevel(uint16_t lamp, uint8_t level) {
    const auto it = m_byLamp.find(lamp);
    if (it == m_byLamp.end()) return;
    for (const Channel& channel : it->second) {
      uint8_t& was = m_inserts[channel.insert].levels[channel.color];
      if (was != level) {
        was = level;
        m_inserts[channel.insert].touched = true;
      }
    }
  }

  // What the levels set since the last call change for the boards.
  std::vector<Change> TakeChanges() {
    std::vector<Change> changes;
    for (Insert& insert : m_inserts) {
      if (!insert.touched) continue;
      insert.touched = false;
      Change change;
      change.number = insert.number;
      const int top =
          *std::max_element(insert.levels.begin(), insert.levels.end());
      change.on = top > kDarkLevel;
      change.onChanged = change.on != insert.on;
      insert.on = change.on;
      if (change.on) {
        std::array<uint8_t, 3> steps{};
        for (size_t c = 0; c < steps.size(); ++c) {
          steps[c] = Step(insert, c, top);
        }
        change.colorChanged = !insert.hasColor || steps != insert.steps;
        insert.steps = steps;
        insert.hasColor = true;
      }
      change.rgb = Rgb(insert.steps);
      if (change.onChanged || change.colorChanged) changes.push_back(change);
    }
    return changes;
  }

 private:
  struct Insert {
    uint16_t number = 0;
    std::array<uint8_t, 3> levels{};
    std::array<uint8_t, 3> steps{};
    bool on = false;
    bool hasColor = false;
    bool touched = false;
  };
  struct Channel {
    size_t insert;
    size_t color;
  };

  static uint8_t Step(const Insert& insert, size_t c, int top) {
    const int scaled = insert.levels[c] * kTopStep * 100 / top;
    // A dim insert's levels are coarse, so the edge is wider there. Off and
    // full are colors of their own and have no edge to flicker at.
    const int edge = 65 + kTopStep * 50 / top;
    if (insert.hasColor && scaled != 0 && scaled != kTopStep * 100 &&
        std::abs(scaled - insert.steps[c] * 100) <= edge) {
      return insert.steps[c];
    }
    return static_cast<uint8_t>((scaled + 50) / 100);
  }

  static uint32_t Rgb(const std::array<uint8_t, 3>& steps) {
    uint32_t rgb = 0;
    for (const uint8_t step : steps) rgb = rgb << 8 | step * 255u / kTopStep;
    return rgb;
  }

  std::vector<Insert> m_inserts;
  std::map<uint16_t, std::vector<Channel>> m_byLamp;
};

}  // namespace ppuc

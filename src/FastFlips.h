#pragma once

#include <chrono>
#include <cstdint>
#include <set>
#include <utility>
#include <vector>

namespace ppuc {

// Which outputs' board-local fast-flip the host has switched off, and what of
// that still has to go out (io-boards EVENT_SOURCE_FAST_FLIP, firmware 0.5.10).
//
// Every output's fast-flip is on unless the host says otherwise, so only the
// ones switched off are kept. A change goes out at once. The outputs that are
// off go out again
//
// - after a session resync: a trigger sent while a board was out of step was
//   dropped by it;
// - about once a second: a trigger is never answered, and one lost to a bad
//   frame would leave a jet firing through a mode that switched it off, or a
//   flipper the host drives firing from its own button as well. The board acts
//   on a change only, so the repeat costs a few bytes and nothing else.
//
// "On" is not repeated: it is what a board does anyway after a restart, and an
// "on" that was lost is put right by nothing worse than the output staying off
// until the next change. Not thread-safe; RS485Comm holds a mutex around it.
class FastFlipTable {
 public:
  using Clock = std::chrono::steady_clock;
  static constexpr std::chrono::milliseconds kRepeat{1000};

  // False when it is already so.
  bool Set(uint16_t coil, bool enabled) {
    const bool changed = enabled ? m_off.erase(coil) > 0
                                 : m_off.insert(coil).second;
    if (changed) {
      m_changes.emplace_back(coil, enabled);
    }
    return changed;
  }

  bool IsEnabled(uint16_t coil) const { return m_off.count(coil) == 0; }

  // After a session resync: every output that is off, at the next look.
  void MarkResendDue() { m_resendDue = true; }

  // Forgets everything: the boards turn every fast-flip on with a restart.
  void Reset() {
    m_off.clear();
    m_changes.clear();
    m_resendDue = false;
    m_nextRepeatAt = Clock::time_point{};
  }

  // What has to go out now, as (coil, enabled), in order.
  std::vector<std::pair<uint16_t, bool>> TakeDue(Clock::time_point now) {
    std::vector<std::pair<uint16_t, bool>> due;
    due.swap(m_changes);
    if (!m_off.empty() && (m_resendDue || now >= m_nextRepeatAt)) {
      const size_t changes = due.size();
      for (uint16_t coil : m_off) {
        bool sent = false;
        for (size_t i = 0; i < changes && !sent; ++i) {
          sent = due[i].first == coil;
        }
        if (!sent) {
          due.emplace_back(coil, false);
        }
      }
      m_nextRepeatAt = now + kRepeat;
    }
    m_resendDue = false;
    return due;
  }

 private:
  std::set<uint16_t> m_off;
  std::vector<std::pair<uint16_t, bool>> m_changes;
  bool m_resendDue = false;
  Clock::time_point m_nextRepeatAt{};
};

}  // namespace ppuc

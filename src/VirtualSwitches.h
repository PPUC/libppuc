#pragma once

#include <chrono>
#include <cstdint>
#include <map>
#include <vector>

namespace ppuc {

// When the switches of a virtual board outside the switch chain go out.
//
// A virtual board's switches reach the bus as the board's reply when the
// chain's token gets to it (RS485Comm::ReceiveSwitchStateChain). A board that
// is not polled (`pollEvents: false`, a host-owned board carrying only the
// tilt inhibit switch) is never in the chain, so the host puts its state on
// the bus by itself: a SwitchState frame that hands the token to no board,
// sent between two polls. Every board merges it as it merges another board's
// reply. It costs the switch round trip nothing.
//
// Every board passes on its whole switch bitmap with its own replies, so a
// board that missed the frame would carry the old state back to the others:
// a tilt inhibit that never arrived, or worse, one that never went away and
// keeps the flippers dead. So the state goes out
//
// - at once when a switch changes, and on the next kChangeRepeats - 1 looks
//   after it;
// - after a session resync: the boards dropped what came in the old epoch;
// - about once a second whatever it is: a few bytes, and a board that drifted
//   is put right within that.
//
// Not thread-safe; RS485Comm holds a mutex around it.
class OffChainVirtualSwitches {
 public:
  using Clock = std::chrono::steady_clock;
  static constexpr int kChangeRepeats = 3;
  static constexpr std::chrono::milliseconds kRepeat{1000};

  // The virtual boards with switches, for a new session. Their state goes
  // out at the next look.
  void Track(const std::vector<uint8_t>& boards) {
    m_pending.clear();
    for (const uint8_t board : boards) {
      m_pending[board] = 1;
    }
    m_nextRepeatAt = Clock::time_point{};
  }

  void Changed(uint8_t board) {
    const auto it = m_pending.find(board);
    if (it != m_pending.end()) {
      it->second = kChangeRepeats;
    }
  }

  void MarkResendDue() {
    for (auto& [board, repeats] : m_pending) {
      if (repeats == 0) {
        repeats = 1;
      }
    }
  }

  // The boards whose state goes out now, by number.
  std::vector<uint8_t> TakeDue(Clock::time_point now) {
    std::vector<uint8_t> due;
    if (m_pending.empty()) {
      return due;
    }
    const bool repeat = now >= m_nextRepeatAt;
    for (auto& [board, repeats] : m_pending) {
      if (repeats > 0 || repeat) {
        due.push_back(board);
        if (repeats > 0) {
          --repeats;
        }
      }
    }
    if (repeat) {
      m_nextRepeatAt = now + kRepeat;
    }
    return due;
  }

 private:
  // Per tracked board: how many looks still send it, apart from the repeat.
  std::map<uint8_t, int> m_pending;
  Clock::time_point m_nextRepeatAt{};
};

}  // namespace ppuc

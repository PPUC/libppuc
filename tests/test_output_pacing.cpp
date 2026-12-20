// When the run loop sends its next output frame (OutputPacing.h).
//
// After the chain (the default), OutputFrameIntervalMs is the quiet time
// after each switch chain. At a fixed rate it is the period, with the chain
// inside it, and never less than the minimum gap after the chain.

#include <chrono>
#include <thread>

#include "OutputPacing.h"
#include "doctest.h"

using ppuc::FixedRateFrameDue;
using Clock = ppuc::PacingClock;
using std::chrono::microseconds;
using std::chrono::milliseconds;

TEST_CASE("fixed rate: the first frame is due at once") {
  const auto due =
      FixedRateFrameDue({}, {}, milliseconds(4), microseconds(500));
  CHECK(due <= Clock::now());
}

TEST_CASE("fixed rate: a short chain leaves the rest of the interval") {
  const auto frame = Clock::now();
  // Five boards: frame on the wire and chain take 3.5 ms of the 4.
  const auto chainEnd = frame + microseconds(3500);
  CHECK(FixedRateFrameDue(frame, chainEnd, milliseconds(4),
                          microseconds(500)) == frame + milliseconds(4));
}

TEST_CASE("fixed rate: a long chain still gets its quiet gap") {
  const auto frame = Clock::now();
  const auto chainEnd = frame + microseconds(3800);
  CHECK(FixedRateFrameDue(frame, chainEnd, milliseconds(4),
                          microseconds(500)) == chainEnd + microseconds(500));
  // A chain longer than the interval: back to back, gap between passes.
  const auto late = frame + microseconds(6000);
  CHECK(FixedRateFrameDue(frame, late, milliseconds(4), microseconds(500)) ==
        late + microseconds(500));
}

TEST_CASE("fixed rate: a gap of 0 lets the bus run back to back") {
  const auto frame = Clock::now();
  const auto chainEnd = frame + microseconds(4200);
  CHECK(FixedRateFrameDue(frame, chainEnd, milliseconds(4), microseconds(0)) ==
        chainEnd);
}

TEST_CASE("on-time timers are a macOS matter") {
  // On a thread of its own, as the run loop's: the policy stays with it.
  bool set = false;
  std::thread([&set] {
    set = ppuc::UseOnTimeTimersForThisThread(4000);
  }).join();
#ifdef __APPLE__
  CHECK(set);
#else
  CHECK_FALSE(set);
#endif
}

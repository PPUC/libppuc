#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>

#ifdef __APPLE__
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <pthread.h>
#endif

namespace ppuc {

// When the run loop sends its next output frame.
//
// AfterChain (the default, Runtime.OutputFrameFixedRate off): the loop waits
// the whole OutputFrameIntervalMs after each pass, so one pass takes the
// interval plus the output frame on the wire plus the switch chain. On Dirty
// Harry's five boards that is 4 + 0.9 + 2.6 ms: about 130 output frames a
// second, not 250. OutputFrameIntervalMs is the quiet time after the chain.
// Every cabinet measured so far ran like this.
//
// FixedRate (Runtime.OutputFrameFixedRate on): a frame every
// OutputFrameIntervalMs, measured from the start of the last one, as
// io-boards' own test host does. The chain fits inside the interval. Never
// sooner than OutputFrameMinGapUs after the chain ended, though: the last
// board must have released the bus, and a slow adapter gets its reserve. A
// chain longer than the interval minus the gap runs the bus back to back with
// that gap between passes.
enum class OutputFramePacing : uint8_t { AfterChain, FixedRate };

using PacingClock = std::chrono::steady_clock;

// The earliest a fixed-rate frame may go out. `lastFrameAt` is when the last
// output frame was sent, `chainEndAt` when the host had the last switch reply
// of its chain (or sent the frame, when nobody was polled). Time points that
// were never set are the clock's epoch, so the first frame is due at once.
inline PacingClock::time_point FixedRateFrameDue(
    PacingClock::time_point lastFrameAt, PacingClock::time_point chainEndAt,
    std::chrono::milliseconds interval, std::chrono::microseconds minGap) {
  return std::max(lastFrameAt + interval, chainEndAt + minGap);
}

// Waits on macOS's timers come late: a normal thread's 4 ms sleep, condition
// wait or read timeout takes about 5.8 ms there (timer leeway grows with the
// wait, ~45 %), so a Mac measured the run loop a quarter slower than a Pi. A
// time-constraint thread is woken on time (4.02 ms). The run loop mostly
// waits, so it stays far inside the computation it claims. Linux and Windows:
// nothing to do. Returns whether the policy was set.
inline bool UseOnTimeTimersForThisThread(uint32_t periodUs) {
#ifdef __APPLE__
  mach_timebase_info_data_t timebase;
  if (mach_timebase_info(&timebase) != KERN_SUCCESS || timebase.numer == 0) {
    return false;
  }
  const auto ticks = [&](uint64_t us) {
    return static_cast<uint32_t>(us * 1000ull * timebase.denom /
                                 timebase.numer);
  };
  const uint64_t period = std::max<uint64_t>(periodUs, 1000);
  thread_time_constraint_policy_data_t policy;
  policy.period = ticks(period);
  policy.computation = ticks(500);
  policy.constraint = ticks(period);
  policy.preemptible = 1;
  return thread_policy_set(pthread_mach_thread_np(pthread_self()),
                           THREAD_TIME_CONSTRAINT_POLICY,
                           reinterpret_cast<thread_policy_t>(&policy),
                           THREAD_TIME_CONSTRAINT_POLICY_COUNT) == KERN_SUCCESS;
#else
  (void)periodUs;
  return false;
#endif
}

}  // namespace ppuc

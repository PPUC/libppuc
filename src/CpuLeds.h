#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <set>
#include <thread>
#include <utility>
#include <vector>

#include "PPUC_structs.h"
#include "io-boards/Event.h"

namespace ppuc {

// The effects of the LED strings on the PPUC/CPU (`cpuLedStripes`): which one
// each segment shows, decided the way EffectsController decides it for the
// strings of an IO board. A game's author must not have to know which of the
// two a string hangs on, so where the board does something odd, this does the
// same:
//
// - An effect starts when an event equals its trigger in source, number and
//   value. Several may start from one event, in the order of the configuration.
// - Segments are independent. On one segment only one effect runs.
// - While one runs, only a higher priority replaces it. An equal or lower one
//   is not remembered, and the running effect does not start again either.
// - A replaced effect is gone, unless its repeat is -2: that one comes back
//   when the segment is free, the highest priority first.
// - After `duration` ms an effect starts again: `repeat` more times, or for
//   ever for -1 and -2. Then the segment is dark. Duration 0 never ends.
// - Effects with another `mode` than 0 or -1 never start; nothing sets a mode.
//
// tests/test_cpu_leds.cpp runs both side by side with the board simulator.
// Change one, and the other has to follow (io-boards src/EffectsController.cpp).
//
// Not thread safe; times are milliseconds of a clock that may wrap.
class LedEffectScheduler {
 public:
  struct Effect {
    PPUCCpuLedEffect shown;  // channel and segment say where
    uint32_t durationMs = 0;
    int priority = 0;
    int repeat = 0;
    int mode = 0;
  };

  // Returns the number AddTrigger() wants.
  size_t AddEffect(const Effect& effect) {
    m_effects.push_back({effect, false, 0, 0});
    return m_effects.size() - 1;
  }

  void AddTrigger(size_t effect, uint8_t source, uint16_t number,
                  uint8_t value) {
    const Trigger added{effect, source, number, value, false};
    // As on a board, a second effect with the same trigger, segment, priority,
    // repeat and mode takes the place of the first.
    for (Trigger& t : m_triggers) {
      const Effect& a = m_effects[t.effect].config;
      const Effect& b = m_effects[effect].config;
      if (SameSegment(a, b) && t.source == source && t.number == number &&
          t.value == value && a.priority == b.priority &&
          a.repeat == b.repeat && a.mode == b.mode) {
        t = added;
        return;
      }
    }
    m_triggers.push_back(added);
  }

  bool Empty() const { return m_triggers.empty(); }

  // Lamps that start something here. They may have no other use.
  std::set<uint16_t> TriggerLamps() const {
    std::set<uint16_t> lamps;
    for (const Trigger& t : m_triggers) {
      if (t.source == EVENT_SOURCE_LIGHT) lamps.insert(t.number);
    }
    return lamps;
  }

  void HandleEvent(uint8_t source, uint16_t number, uint8_t value,
                   uint32_t now) {
    // The host sets lamps again and again. A board sees only the changes, and
    // begins with every lamp off.
    if (source == EVENT_SOURCE_LIGHT) {
      const bool changed = value ? m_lampsOn.insert(number).second
                                 : m_lampsOn.erase(number) != 0;
      if (!changed) return;
    }
    // What ended before the event is over.
    Update(now);
    for (Trigger& t : m_triggers) {
      const Effect& config = m_effects[t.effect].config;
      if (t.source != source || t.number != number || t.value != value ||
          (config.mode != 0 && config.mode != -1)) {
        continue;
      }
      Trigger* running = FindRunning(config);
      if (running) {
        const Effect& current = m_effects[running->effect].config;
        if (config.priority <= current.priority) continue;
        if (current.repeat == -2) running->suspended = true;
        Terminate(m_effects[running->effect]);
      }
      t.suspended = false;
      Start(m_effects[t.effect], config.repeat, now);
    }
  }

  void Update(uint32_t now) {
    for (Running& e : m_effects) {
      if (!e.running || e.config.durationMs == 0 ||
          now - e.startedAt <= e.config.durationMs) {
        continue;
      }
      if (e.repeatsLeft > 0) {
        Start(e, e.repeatsLeft - 1, now);
      } else if (e.repeatsLeft < 0) {
        Start(e, e.repeatsLeft, now);
      } else {
        Terminate(e);
      }
    }
    for (const Trigger& t : m_triggers) {
      const Effect& config = m_effects[t.effect].config;
      if (FindRunning(config)) continue;
      Trigger* best = nullptr;
      for (Trigger& other : m_triggers) {
        const Effect& o = m_effects[other.effect].config;
        if (other.suspended && SameSegment(o, config) &&
            (!best || o.priority > m_effects[best->effect].config.priority)) {
          best = &other;
        }
      }
      if (best) {
        best->suspended = false;
        Start(m_effects[best->effect], m_effects[best->effect].config.repeat,
              now);
      }
    }
  }

  // Milliseconds until Update() has something to do; nothing if only an event
  // can change anything.
  std::optional<uint32_t> NextUpdateIn(uint32_t now) const {
    std::optional<uint32_t> next;
    for (const Running& e : m_effects) {
      if (!e.running || e.config.durationMs == 0) continue;
      const uint32_t ran = now - e.startedAt;
      const uint32_t left =
          ran > e.config.durationMs ? 0 : e.config.durationMs - ran + 1;
      if (!next || left < *next) next = left;
    }
    return next;
  }

  // Everything off and every lamp forgotten, as a board after a restart.
  void Reset() {
    for (Running& e : m_effects) {
      if (e.running) Terminate(e);
    }
    for (Trigger& t : m_triggers) t.suspended = false;
    m_lampsOn.clear();
  }

  // What segments show now, for those where it changed since the last call.
  // Of several changes to a segment only the last is left.
  std::vector<PPUCCpuLedEffect> TakeChanges() {
    return std::exchange(m_changes, {});
  }

 private:
  struct Running {
    Effect config;
    bool running;
    uint32_t startedAt;
    int repeatsLeft;
  };

  // An effect with a name and a simpleTrigger has two of these.
  struct Trigger {
    size_t effect;
    uint8_t source;
    uint16_t number;
    uint8_t value;
    bool suspended;
  };

  static bool SameSegment(const Effect& a, const Effect& b) {
    return a.shown.channel == b.shown.channel &&
           a.shown.segment == b.shown.segment;
  }

  Trigger* FindRunning(const Effect& where) {
    for (Trigger& t : m_triggers) {
      if (m_effects[t.effect].running &&
          SameSegment(m_effects[t.effect].config, where)) {
        return &t;
      }
    }
    return nullptr;
  }

  void Start(Running& e, int repeat, uint32_t now) {
    e.running = true;
    e.startedAt = now;
    e.repeatsLeft = repeat;
    Show(e.config.shown);
  }

  void Terminate(Running& e) {
    e.running = false;
    PPUCCpuLedEffect dark;
    dark.channel = e.config.shown.channel;
    dark.segment = e.config.shown.segment;
    Show(dark);
  }

  void Show(const PPUCCpuLedEffect& effect) {
    for (PPUCCpuLedEffect& change : m_changes) {
      if (change.channel == effect.channel &&
          change.segment == effect.segment) {
        change = effect;
        return;
      }
    }
    m_changes.push_back(effect);
  }

  std::vector<Running> m_effects;
  std::vector<Trigger> m_triggers;
  std::set<uint16_t> m_lampsOn;
  std::vector<PPUCCpuLedEffect> m_changes;
};

// Runs a LedEffectScheduler: takes events from any thread without ever waiting
// for the callback, and calls the callback from a thread of its own, so a slow
// receiver delays neither the bus nor the game.
class CpuLeds {
 public:
  using Callback = std::function<void(const PPUCCpuLedEffect&)>;

  ~CpuLeds() { Stop(); }

  void Configure(LedEffectScheduler scheduler) {
    Stop();
    m_scheduler = std::move(scheduler);
    m_configured = !m_scheduler.Empty();
    StartIfNeeded();
  }

  // The previous callback is not called any more once this returns.
  void SetCallback(Callback callback) {
    Stop();
    m_callback = std::move(callback);
    StartIfNeeded();
  }

  void HandleEvent(uint8_t source, uint16_t number, uint8_t value) {
    if (!m_configured) return;
    {
      std::lock_guard<std::mutex> lock(m_mutex);
      m_scheduler.HandleEvent(source, number, value, Now());
    }
    m_wake.notify_one();
  }

  void Reset() {
    if (!m_configured) return;
    {
      std::lock_guard<std::mutex> lock(m_mutex);
      m_scheduler.Reset();
    }
    m_wake.notify_one();
  }

 private:
  static uint32_t Now() {
    return static_cast<uint32_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
  }

  void StartIfNeeded() {
    if (!m_configured || !m_callback) return;
    m_stop = false;
    m_thread = std::thread([this] { Run(); });
  }

  void Stop() {
    if (!m_thread.joinable()) return;
    {
      std::lock_guard<std::mutex> lock(m_mutex);
      m_stop = true;
    }
    m_wake.notify_one();
    m_thread.join();
  }

  void Run() {
    std::unique_lock<std::mutex> lock(m_mutex);
    while (!m_stop) {
      m_scheduler.Update(Now());
      const std::vector<PPUCCpuLedEffect> changes = m_scheduler.TakeChanges();
      if (!changes.empty()) {
        lock.unlock();
        for (const PPUCCpuLedEffect& change : changes) m_callback(change);
        lock.lock();
        continue;
      }
      if (const auto next = m_scheduler.NextUpdateIn(Now())) {
        m_wake.wait_for(lock, std::chrono::milliseconds(*next));
      } else {
        m_wake.wait(lock);
      }
    }
  }

  LedEffectScheduler m_scheduler;
  // Written only by Configure(), which comes before any event.
  bool m_configured = false;
  Callback m_callback;
  std::thread m_thread;
  std::mutex m_mutex;
  std::condition_variable m_wake;
  bool m_stop = false;
};

}  // namespace ppuc

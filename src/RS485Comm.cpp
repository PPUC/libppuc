#include "RS485Comm.h"

#include <algorithm>
#include <string>

#include "io-boards/PPUCTimings.h"

#if defined(__linux__)
#include <fcntl.h>
#include <linux/serial.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#endif

namespace {
const char* SwitchStatusFlagName(uint8_t flag) {
  switch (flag) {
    case ppuc::v2::kStatusInSync:
      return "in-sync";
    case ppuc::v2::kStatusNeedsSetup:
      return "needs-setup";
    case ppuc::v2::kStatusMappingIncomplete:
      return "mapping-incomplete";
    case ppuc::v2::kStatusSequenceGap:
      return "sequence-gap";
    case ppuc::v2::kStatusParserResynced:
      return "parser-resynced";
    case ppuc::v2::kStatusSwitchOverflow:
      return "switch-overflow";
    default:
      return "unknown";
  }
}
}  // namespace

#if defined(__linux__)
namespace {
bool ShouldEnableHardwareRs485(const char* device) {
  const char* force = getenv("PPUC_RS485_HW");
  if (force && strcmp(force, "1") == 0) {
    return true;
  }
  if (!device) {
    return false;
  }

  // Raspberry Pi UART commonly used with RS485 overlay.
  return strcmp(device, "/dev/ttyAMA0") == 0 ||
         strcmp(device, "/dev/serial0") == 0;
}

void TryEnableHardwareRs485(const char* device, bool debug) {
  if (!ShouldEnableHardwareRs485(device)) {
    return;
  }

  const int fd = open(device, O_RDWR | O_NOCTTY);
  if (fd < 0) {
    if (debug) {
      printf("RS485 HW mode: could not open %s for TIOCSRS485\n", device);
    }
    return;
  }

  struct serial_rs485 rs485;
  memset(&rs485, 0, sizeof(rs485));
  rs485.flags |= SER_RS485_ENABLED | SER_RS485_RTS_ON_SEND;
  rs485.flags &= ~SER_RS485_RTS_AFTER_SEND;
  rs485.delay_rts_before_send = 0;
  rs485.delay_rts_after_send = 0;

  if (ioctl(fd, TIOCSRS485, &rs485) < 0) {
    if (debug) {
      printf("RS485 HW mode: TIOCSRS485 failed on %s\n", device);
    }
  } else if (debug) {
    printf("RS485 HW mode enabled on %s (RTS as DE)\n", device);
  }

  close(fd);
}
}  // namespace
#endif

#if defined(__APPLE__)
namespace {
std::string NormalizeSerialDevice(const char* device, bool debug) {
  if (!device) {
    return {};
  }

  const std::string name(device);
  const std::string ttyPrefix = "/dev/tty.";
  if (name.rfind(ttyPrefix, 0) == 0) {
    const std::string normalized = "/dev/cu." + name.substr(ttyPrefix.size());
    if (debug) {
      printf("macOS serial: using callout device %s instead of %s\n",
             normalized.c_str(), name.c_str());
    }
    return normalized;
  }

  return name;
}
}  // namespace
#endif

RS485Comm::RS485Comm() {
  m_pThread = NULL;
  m_pSerialPort = NULL;
  m_pSerialPortConfig = NULL;
  m_runtimeConfig = ppuc::v2::RuntimeConfig();
  m_nextSwitchPollAt = std::chrono::steady_clock::now();
  m_nextSwitchRefreshAt = std::chrono::steady_clock::time_point::max();
}

RS485Comm::~RS485Comm() {
  Disconnect();

  if (m_pThread) {
    delete m_pThread;
    m_pThread = NULL;
  }
}

void RS485Comm::SetLogMessageCallback(PPUC_LogMessageCallback callback,
                                      const void* userData) {
  m_logMessageCallback = callback;
  m_logMessageUserData = userData;
}

void RS485Comm::LogMessage(const char* format, ...) {
  if (!m_logMessageCallback) {
    return;
  }

  va_list args;
  va_start(args, format);
  (*(m_logMessageCallback))(format, args, m_logMessageUserData);
  va_end(args);
}

void RS485Comm::SetDebug(bool debug) { m_debug = debug; }

void RS485Comm::SetDebugErrors(bool debugErrors) {
  m_debugErrors = debugErrors;
}

void RS485Comm::SetSwitchReplyDelayUs(uint32_t delayUs) {
  m_switchReplyDelayUs = delayUs;
}

void RS485Comm::SetSwitchRefreshIdleMs(uint32_t idleMs) {
  m_switchRefreshIdleMs = idleMs;
  m_nextSwitchRefreshAt =
      idleMs == 0
          ? std::chrono::steady_clock::time_point::max()
          : std::chrono::steady_clock::now() + std::chrono::milliseconds(idleMs);
}

void RS485Comm::SetOutputFrameIntervalMs(uint32_t intervalMs) {
  m_outputFrameIntervalMs =
      intervalMs == 0 ? RS485_COMM_DEFAULT_OUTPUT_FRAME_INTERVAL_MS : intervalMs;
}

void RS485Comm::SetCoilHoldFrames(uint8_t holdFrames) {
  std::lock_guard<std::mutex> lock(m_stateMutex);
  m_coilHoldFrameCount = holdFrames;
}

void RS485Comm::DebugPrintf(const char* format, ...) {
  if (!m_debug) {
    return;
  }

  char buffer[1024];
  va_list args;
  va_start(args, format);
  vsnprintf(buffer, sizeof(buffer), format, args);
  va_end(args);

  const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::system_clock::now().time_since_epoch())
                       .count();
  printf("%lld DEBUG: %s", static_cast<long long>(now), buffer);
  if (buffer[0] == '\0' || buffer[strlen(buffer) - 1] != '\n') {
    printf("\n");
  }
}

void RS485Comm::ReportAnomaly(Anomaly kind, const char* format, ...) {
  va_list args;
  va_start(args, format);
  ReportAnomalyV(kind, /*rateLimit*/ true, format, args);
  va_end(args);
}

void RS485Comm::ReportAnomalyOnce(Anomaly kind, const char* format, ...) {
  // For faults that are already deduplicated by something more specific than
  // "same kind within five seconds" - see ReportUnmappedDevice, where the
  // number is the diagnosis and the per-kind limiter would report one and
  // swallow the rest.
  va_list args;
  va_start(args, format);
  ReportAnomalyV(kind, /*rateLimit*/ false, format, args);
  va_end(args);
}

void RS485Comm::ReportAnomalyV(Anomaly kind, bool rateLimit, const char* format,
                               va_list args) {
  // Always *recorded*, printed only when someone is watching.
  //
  // ppuc-pinmame normally runs headless on a read-only Raspberry Pi: no
  // filesystem to log to, no console to print to, and nobody reading stdout.
  // So the counters and the in-memory ring are the real output, and printing
  // is for the case where it was started by hand over ssh.
  //
  // Rate limited per kind rather than silenced: a broken bus can raise the same
  // fault every cycle, and neither the ring nor a terminal is served by 100
  // identical lines a second. The first occurrence is recorded immediately, so
  // nothing is missed entirely; repeats are counted and folded into the next
  // entry, so the ring keeps a span of history rather than one bad millisecond.
  static constexpr auto kRepeatInterval = std::chrono::seconds(5);

  AnomalyState& state = m_anomalies[static_cast<size_t>(kind)];
  ++state.total;

  // Held across the print as well: the rate limiter is what keeps this cheap,
  // so contention is at most one thread per kind per interval.
  std::lock_guard<std::mutex> lock(m_anomalyMutex);

  const auto now = std::chrono::steady_clock::now();
  if (rateLimit && state.everRecorded &&
      (now - state.lastRecord) < kRepeatInterval) {
    ++state.suppressed;
    return;
  }

  char buffer[1024];
  vsnprintf(buffer, sizeof(buffer), format, args);

  const auto wallMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::system_clock::now().time_since_epoch())
                          .count();

  char repeats[96] = {0};
  if (state.suppressed > 0) {
    snprintf(repeats, sizeof(repeats), " (+%u more in the last %llds)",
             state.suppressed,
             static_cast<long long>(kRepeatInterval.count()));
  }

  AnomalyLogEntry& entry = m_anomalyLog[m_anomalyLogHead];
  snprintf(entry.text, sizeof(entry.text), "%s%s", buffer, repeats);
  entry.wallMs = static_cast<int64_t>(wallMs);
  m_anomalyLogHead = (m_anomalyLogHead + 1) % kAnomalyLogSize;
  if (m_anomalyLogCount < kAnomalyLogSize) {
    ++m_anomalyLogCount;
  }

  // Only when somebody asked to watch. See the note above.
  if (m_debug || m_debugErrors) {
    printf("%lld PPUC ERROR: %s%s\n", static_cast<long long>(wallMs), buffer,
           repeats);
    fflush(stdout);
  }

  state.suppressed = 0;
  state.lastRecord = now;
  state.everRecorded = true;
}

namespace {
const char* AnomalyName(RS485Comm::Anomaly kind) {
  switch (kind) {
    case RS485Comm::Anomaly::SerialWrite: return "serial write";
    case RS485Comm::Anomaly::FrameCrc: return "frame CRC";
    case RS485Comm::Anomaly::ConfigAck: return "config ack";
    case RS485Comm::Anomaly::SwitchChainMiss: return "switch chain miss";
    case RS485Comm::Anomaly::UnmappedDevice: return "unmapped device number";
    case RS485Comm::Anomaly::EpochMismatch: return "epoch mismatch";
    case RS485Comm::Anomaly::BoardStatus: return "board status";
    case RS485Comm::Anomaly::QueueOverflow: return "output queue overflow";
    case RS485Comm::Anomaly::SessionResync: return "session resync";
    case RS485Comm::Anomaly::StaleSwitchReply: return "stale switch reply";
    case RS485Comm::Anomaly::BoardSuspended: return "board suspended";
    default: return "unknown";
  }
}
}  // namespace

std::vector<std::string> RS485Comm::GetRecentAnomalies() const {
  std::lock_guard<std::mutex> lock(
      const_cast<std::mutex&>(m_anomalyMutex));

  std::vector<std::string> out;
  out.reserve(m_anomalyLogCount);
  // Oldest first. Once the ring has wrapped, the oldest entry is the one the
  // head is about to overwrite.
  const size_t start = (m_anomalyLogCount == kAnomalyLogSize)
                           ? m_anomalyLogHead
                           : 0;
  for (size_t i = 0; i < m_anomalyLogCount; ++i) {
    const AnomalyLogEntry& e =
        m_anomalyLog[(start + i) % kAnomalyLogSize];
    out.emplace_back(std::to_string(e.wallMs) + " " + e.text);
  }

  // A burst that stopped is otherwise invisible here: its repeats sit in the
  // suppression counter waiting for a next occurrence that may never arrive.
  // Report what is still pending so the last thing to go wrong is not the one
  // thing missing from the record.
  for (size_t i = 0; i < static_cast<size_t>(Anomaly::Count); ++i) {
    const uint32_t pending = m_anomalies[i].suppressed;
    if (pending == 0) {
      continue;
    }
    out.emplace_back(std::string("(") + std::to_string(pending) +
                     " further " + AnomalyName(static_cast<Anomaly>(i)) +
                     " occurrence(s) not recorded individually)");
  }
  return out;
}

int64_t RS485Comm::SwitchReplyWindowUs() const {
  const uint32_t boardCount = m_switchBoardCounter == 0 ? 1 : m_switchBoardCounter;
  // Preserve the previously working fixed host-side reply window when no
  // experimental per-board delay is configured. The CLI knob adds budget on
  // top of this known baseline instead of replacing it.
  // The host window needs to cover one polling cycle plus the board-side
  // debounce interval and a bit of serial/loop jitter. The previous 30 ms
  // baseline is still marginal on some runs with trough/outhole switches.
  const int64_t baseUs = 40000;
  const int64_t configuredDelayUs =
      static_cast<int64_t>(m_switchReplyDelayUs) * static_cast<int64_t>(boardCount);
  return baseUs + configuredDelayUs;
}

uint32_t RS485Comm::SwitchReadTimeoutMs() const {
  // Keep the total chain window generous, but avoid a disproportionately long
  // per-read block when the configured board-side reply delay is very small.
  const uint32_t derivedMs =
      static_cast<uint32_t>((m_switchReplyDelayUs + 999) / 1000) + 1;
  return std::max<uint32_t>(RS485_COMM_SERIAL_READ_TIMEOUT, derivedMs);
}

bool RS485Comm::WriteBytes(const char* context, const uint8_t* buffer,
                           size_t size) {
  if (m_pSerialPort == NULL) {
    return false;
  }

  const int written = sp_blocking_write(m_pSerialPort, buffer, size,
                                        RS485_COMM_SERIAL_WRITE_TIMEOUT);
  if (written == static_cast<int>(size)) {
    return true;
  }

  if (written < 0) {
    char* errorMessage = sp_last_error_message();
    if (errorMessage) {
      ReportAnomaly(Anomaly::SerialWrite, "Serial write failed for %s: %s",
                    context, errorMessage);
      sp_free_error_message(errorMessage);
    } else {
      ReportAnomaly(Anomaly::SerialWrite,
                    "Serial write failed for %s: libserialport error %d",
                    context, written);
    }
  } else {
    ReportAnomaly(Anomaly::SerialWrite,
                  "Serial write incomplete for %s: wrote %d of %zu bytes",
                  context, written, size);
  }

  return false;
}

void RS485Comm::Run() {
  m_stopRequested = false;
  m_nextSwitchPollAt =
      std::chrono::steady_clock::now() +
      std::chrono::milliseconds(RS485_COMM_SWITCH_POLL_STARTUP_HOLD_MS);
  m_nextSwitchRefreshAt =
      m_switchRefreshIdleMs == 0
          ? std::chrono::steady_clock::time_point::max()
          : std::chrono::steady_clock::now() +
                std::chrono::milliseconds(m_switchRefreshIdleMs);
  m_pThread = new std::thread([this]() {
    LogMessage("RS485Comm run thread starting");

    while (!m_stopRequested) {
      // Stand aside for an admin exchange rather than race it for the port.
      // Every sleep below happens while holding the mutex, so competing for it
      // is a contest this loop wins almost every time - which is starvation,
      // not priority. Checked before acquiring, so the wait is bounded by the
      // pass already in flight.
      if (m_adminPortWaiters.load(std::memory_order_acquire) > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        continue;
      }

      // Serial port access is exclusive for the length of one pass.
      //
      // Connect() starts this thread before the host has finished its admin
      // exchanges, so version queries, stats queries and firmware updates all
      // run while this loop is reading the same port. Without this the two
      // races: the poll loop consumes a board's version report and discards it
      // as an unexpected frame, the query times out, and the board is reported
      // as not answering when it had already replied. That was measurable -
      // boards counted a reply transmitted for every query received, while the
      // host saw nothing - and it is why boards queried later, after the
      // startup poll hold expires, failed more often than the first one.
      std::lock_guard<std::recursive_mutex> portLock(m_portMutex);

      uint8_t eventsSent = 0;
      while (eventsSent++ < RS485_COMM_MAX_EVENTS_TO_SEND) {
        Event* event = nullptr;
        m_eventQueueMutex.lock();
        if (!m_events.empty()) {
          event = m_events.front();
          m_events.pop();
        }
        m_eventQueueMutex.unlock();
        if (!event) {
          break;
        }
        SendEvent(event);
        if (event->sourceId == EVENT_SOURCE_EFFECT) {
          std::this_thread::sleep_for(
              std::chrono::microseconds(RS485_COMM_EFFECT_EVENT_SPACING_US));
        }
        delete event;
      }

      if (!m_runtimeEnabled) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        continue;
      }

      // See ResyncBackoff: a resync that keeps failing waits longer each
      // time, and the machine runs on meanwhile.
      if (m_needSessionResync &&
          m_resyncBackoff.Allowed(std::chrono::steady_clock::now())) {
        if (!ResyncSession()) {
          std::this_thread::sleep_for(std::chrono::milliseconds(100));
          continue;
        }
      }

      if (m_flippersEnabled.load() >= 0) {
        const auto flipperNow = std::chrono::steady_clock::now();
        if (m_flipperEnableDue.exchange(false) ||
            flipperNow >= m_nextFlipperEnableAt) {
          Event flipperEnable(EVENT_SOURCE_FLIPPER_ENABLE, 0,
                              m_flippersEnabled.load() > 0 ? 1 : 0);
          SendEvent(&flipperEnable);
          m_nextFlipperEnableAt =
              flipperNow + std::chrono::milliseconds(
                               RS485_COMM_FLIPPER_ENABLE_REPEAT_MS);
        }
      }

      if (m_giProgramsDue.load()) {
        SendDueGiPrograms();
      }

      if (m_lampColorsDue.load()) {
        SendDueLampColor();
      }

      SendDueFastFlips();

      SendDueOffChainVirtualSwitches();

      const auto now = std::chrono::steady_clock::now();
      uint8_t nextBoard = ppuc::v2::kNoBoard;
      if (m_switchBoardCounter > 0 && now >= m_nextSwitchPollAt) {
        nextBoard = m_switchBoards[SwitchChainEntryIndex(
            m_slowSwitchBoardCount, m_switchBoardCounter,
            m_slowSwitchPollDivider, m_switchPollCycle)];
      }
      const bool sendSwitchRefresh =
          nextBoard != ppuc::v2::kNoBoard && m_switchRefreshIdleMs > 0 &&
          now >= m_nextSwitchRefreshAt;
      if (sendSwitchRefresh) {
        // A refresh asks for full state from everyone, so it always starts at
        // the front regardless of where this cycle would have begun.
        nextBoard = m_switchBoards[0];
      }

      QueuedOutputSnapshot snapshot;
      bool haveQueuedSnapshot = false;
      if (!sendSwitchRefresh) {
        std::lock_guard<std::mutex> lock(m_outputQueueMutex);
        if (!m_outputSnapshots.empty()) {
          snapshot = m_outputSnapshots.front();
          m_outputSnapshots.pop();
          haveQueuedSnapshot = true;
          // Whatever woke us is in this frame or one already queued behind it.
          m_coilWakePending = false;
        }
      }

      if (!haveQueuedSnapshot) {
        // Idle until the next frame is due - unless a coil changes first. A
        // coil the ROM fires in answer to a switch, a diverter in front of a
        // moving ball, would otherwise wait out the rest of this interval
        // before it even reached the wire. Lamps and GI do not wake it: they
        // gain nothing perceptible from a few milliseconds and would turn an
        // animation into back-to-back frames.
        //
        // Still holding the port mutex, as the plain sleep did.
        std::unique_lock<std::mutex> lock(m_outputQueueMutex);
        m_outputWake.wait_for(
            lock, std::chrono::milliseconds(m_outputFrameIntervalMs),
            [this] { return m_coilWakePending || m_stopRequested.load(); });
        if (m_coilWakePending) {
          m_coilWakePending = false;
          if (!sendSwitchRefresh && !m_outputSnapshots.empty()) {
            snapshot = m_outputSnapshots.front();
            m_outputSnapshots.pop();
            haveQueuedSnapshot = true;
          }
        }
      }

      uint8_t coilBitmap[ppuc::v2::kMaxCoilBytes] = {0};
      uint8_t lampBitmap[ppuc::v2::kMaxLampBytes] = {0};
      uint8_t giLevels[ppuc::v2::kGiStrings] = {0};
      uint8_t holdFrames[ppuc::v2::kMaxCoilBits] = {0};
      {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        if (haveQueuedSnapshot) {
          memcpy(coilBitmap, snapshot.coilBitmap, sizeof(coilBitmap));
          memcpy(lampBitmap, snapshot.lampBitmap, sizeof(lampBitmap));
          memcpy(giLevels, snapshot.giLevels, sizeof(giLevels));
        } else {
          memcpy(coilBitmap, m_coilBitmap, sizeof(coilBitmap));
          memcpy(lampBitmap, m_lampBitmap, sizeof(lampBitmap));
          memcpy(giLevels, m_giLevels, sizeof(giLevels));
        }
        memcpy(holdFrames, m_coilHoldFrames, sizeof(holdFrames));
        ApplyCoilHoldover(coilBitmap, holdFrames);
      }

      const bool sent =
          sendSwitchRefresh
              ? SendSwitchRefreshFrame(nextBoard)
              : SendOutputStateFrameFromBuffers(nextBoard, coilBitmap,
                                                lampBitmap, giLevels);
      if (!sent) {
        continue;
      }
      if (!sendSwitchRefresh) {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        ConsumeCoilHoldoverLocked(holdFrames);
      }
      if (nextBoard != ppuc::v2::kNoBoard) {
        ++m_switchPollCycle;
        ReceiveSwitchStateChain(nextBoard);
        if (sendSwitchRefresh && m_switchRefreshIdleMs > 0) {
          m_nextSwitchRefreshAt =
              std::chrono::steady_clock::now() +
              std::chrono::milliseconds(m_switchRefreshIdleMs);
        }
      }
    }

    LogMessage("RS485Comm run thread finished");
  });
}

void RS485Comm::QueueEvent(Event* event) {
  if (!event) {
    return;
  }

  switch (event->sourceId) {
    case EVENT_SOURCE_SOLENOID: {
      auto it = m_coilNumberToIndex.find(event->eventId);
      if (it != m_coilNumberToIndex.end() &&
          it->second < ppuc::v2::kMaxCoilBits) {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        const bool coilOn = event->value != 0;
        ppuc::v2::SetBitmapBit(m_coilBitmap, it->second, coilOn);
        if (m_debug) {
          DebugPrintf("Coil %u -> index %u = %u (coilBits=%u)",
                      static_cast<unsigned>(event->eventId),
                      static_cast<unsigned>(it->second), coilOn ? 1u : 0u,
                      static_cast<unsigned>(m_runtimeConfig.coilBits));
        }
        if (coilOn) {
          m_coilHoldFrames[it->second] = m_coilHoldFrameCount;
          m_coilHoldUntil[it->second] =
              std::chrono::steady_clock::now() +
              std::chrono::milliseconds(static_cast<uint32_t>(m_coilHoldFrameCount) *
                                        m_outputFrameIntervalMs);
        }
        QueueOutputSnapshotLocked();
        {
          std::lock_guard<std::mutex> queueLock(m_outputQueueMutex);
          m_coilWakePending = true;
        }
        m_outputWake.notify_one();
      } else {
        ReportUnmappedDevice(DeviceDomain::Coil, event->eventId);
      }
      delete event;
      return;
    }

    case EVENT_SOURCE_LIGHT:
    case EVENT_SOURCE_GI: {
      if (event->sourceId == EVENT_SOURCE_GI) {
        if (event->eventId >= 1 && event->eventId <= ppuc::v2::kGiStrings) {
          std::lock_guard<std::mutex> lock(m_stateMutex);
          m_giLevels[event->eventId - 1] = ppuc::v2::ClampGiLevel(event->value);
        } else {
          // GI strings are fixed at 1..kGiStrings, so this is out of range
          // rather than unmapped, but it is the same class of mistake and the
          // same silence without this.
          ReportUnmappedDevice(DeviceDomain::GiString, event->eventId);
        }
        delete event;
        return;
      }

      auto it = m_lampNumberToIndex.find(event->eventId);
      if (it != m_lampNumberToIndex.end() &&
          it->second < ppuc::v2::kMaxLampBits) {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        ppuc::v2::SetBitmapBit(m_lampBitmap, it->second, event->value != 0);
      } else {
        ReportUnmappedDevice(DeviceDomain::Lamp, event->eventId);
      }
      delete event;
      return;
    }

    case EVENT_RUN:
      m_runtimeEnabled = event->value != 0;
      delete event;
      return;

    case EVENT_READ_SWITCHES:
      delete event;
      return;

    case EVENT_SOURCE_POWER_SCALE:
    case EVENT_SOURCE_EFFECT:
      {
        std::lock_guard<std::mutex> lock(m_eventQueueMutex);
        if (m_events.size() >= RS485_COMM_QUEUE_SIZE_MAX) {
          delete event;
          return;
        }
        m_events.push(event);
      }
      return;
  }

  // Legacy RS485 event packets are no longer part of the active v2 transport.
  // Drop any unhandled event types instead of queueing them for the removed
  // legacy wire path.
  delete event;
}

void RS485Comm::ClearQueuedEvents() {
  std::lock_guard<std::mutex> lock(m_eventQueueMutex);
  while (!m_events.empty()) {
    delete m_events.front();
    m_events.pop();
  }
}

void RS485Comm::ClearQueuedOutputSnapshots() {
  std::lock_guard<std::mutex> lock(m_outputQueueMutex);
  while (!m_outputSnapshots.empty()) {
    m_outputSnapshots.pop();
  }
}

void RS485Comm::ClearOutputState() {
  std::lock_guard<std::mutex> lock(m_stateMutex);
  memset(m_coilBitmap, 0, sizeof(m_coilBitmap));
  memset(m_coilHoldFrames, 0, sizeof(m_coilHoldFrames));
  for (auto& until : m_coilHoldUntil) {
    until = std::chrono::steady_clock::time_point{};
  }
  memset(m_lampBitmap, 0, sizeof(m_lampBitmap));
  memset(m_giLevels, 0, sizeof(m_giLevels));
}

void RS485Comm::ApplyCoilHoldover(uint8_t* coils,
                                  const uint8_t* holdFrames) const {
  const uint16_t coilBits =
      std::min<uint16_t>(m_runtimeConfig.coilBits, ppuc::v2::kMaxCoilBits);
  const auto now = std::chrono::steady_clock::now();
  for (uint16_t i = 0; i < coilBits; ++i) {
    if (holdFrames[i] == 0 && now >= m_coilHoldUntil[i]) {
      continue;
    }
    ppuc::v2::SetBitmapBit(coils, i, true);
  }
}

void RS485Comm::ConsumeCoilHoldoverLocked(const uint8_t* holdFrames) {
  const uint16_t coilBits =
      std::min<uint16_t>(m_runtimeConfig.coilBits, ppuc::v2::kMaxCoilBits);
  for (uint16_t i = 0; i < coilBits; ++i) {
    if (holdFrames[i] == 0 || m_coilHoldFrames[i] == 0) {
      continue;
    }
    --m_coilHoldFrames[i];
  }
}

void RS485Comm::QueueOutputSnapshotLocked() {
  std::lock_guard<std::mutex> queueLock(m_outputQueueMutex);
  if (m_outputSnapshots.size() >= RS485_COMM_OUTPUT_QUEUE_SIZE_MAX) {
    ReportAnomaly(Anomaly::QueueOverflow,
                  "Dropping oldest queued output snapshot: queue_full");
    m_outputSnapshots.pop();
  }

  QueuedOutputSnapshot snapshot;
  memcpy(snapshot.coilBitmap, m_coilBitmap, sizeof(snapshot.coilBitmap));
  memcpy(snapshot.lampBitmap, m_lampBitmap, sizeof(snapshot.lampBitmap));
  memcpy(snapshot.giLevels, m_giLevels, sizeof(snapshot.giLevels));
  m_outputSnapshots.push(snapshot);
}

bool RS485Comm::SendOutputsOffFrame() {
  return SendOutputStateFrame(ppuc::v2::kNoBoard);
}

void RS485Comm::Disconnect() {
  {
    std::lock_guard<std::mutex> queueLock(m_outputQueueMutex);
    m_stopRequested = true;
  }
  m_outputWake.notify_all();

  if (m_pThread && m_pThread->joinable()) {
    m_pThread->join();
    delete m_pThread;
    m_pThread = NULL;
  }

  if (m_pSerialPort == NULL) {
    return;
  }

  // Once the worker thread is down, no queued state changes will be transmitted
  // anymore. Drop them and send a deterministic all-off snapshot instead.
  ClearQueuedEvents();
  ClearQueuedOutputSnapshots();
  ClearOutputState();
  // Board flippers do not take orders from the output bitmap, so the all-off
  // frames below leave them following their buttons. Say so explicitly,
  // twice like the outputs; firmware 0.5.4 also times them out by itself.
  const bool flippersWereManaged = m_flippersEnabled.exchange(-1) >= 0;
  if (flippersWereManaged) {
    Event flippersOff(EVENT_SOURCE_FLIPPER_ENABLE, 0, 0);
    SendEvent(&flippersOff);
  }
  SendOutputsOffFrame();
  std::this_thread::sleep_for(std::chrono::milliseconds(10));
  if (flippersWereManaged) {
    Event flippersOff(EVENT_SOURCE_FLIPPER_ENABLE, 0, 0);
    SendEvent(&flippersOff);
  }
  SendOutputsOffFrame();
  sp_drain(m_pSerialPort);
  std::this_thread::sleep_for(std::chrono::milliseconds(100));

  // Some USB-RS485 adapters/drivers keep modem-control/flow-control state
  // across close/open cycles. Drain and explicitly deassert those lines before
  // closing so the next run starts from a neutral adapter state.
  sp_drain(m_pSerialPort);
  sp_flush(m_pSerialPort, SP_BUF_INPUT);
  sp_set_flowcontrol(m_pSerialPort, SP_FLOWCONTROL_NONE);
  sp_set_rts(m_pSerialPort, SP_RTS_OFF);
  sp_set_dtr(m_pSerialPort, SP_DTR_OFF);

  if (m_pSerialPortConfig != NULL) {
    sp_set_config(m_pSerialPort, m_pSerialPortConfig);
    sp_free_config(m_pSerialPortConfig);
    m_pSerialPortConfig = NULL;
  }

  std::this_thread::sleep_for(std::chrono::milliseconds(100));

  sp_close(m_pSerialPort);
  sp_free_port(m_pSerialPort);
  m_pSerialPort = NULL;
}

bool RS485Comm::RestartBoards() {
  if (m_pSerialPort == NULL) {
    return false;
  }

  m_configFailed = false;
  m_configEarlyAbortLogged = false;
  m_initialConfigAckMissStreak = 0;
  memset(m_initialConfigAckMissesByBoard, 0,
         sizeof(m_initialConfigAckMissesByBoard));
  m_configEarlyAbortBoard = ppuc::v2::kNoBoard;
  m_configAckFailedBoards.clear();
  if (!SendRestartFrame()) {
    return false;
  }
  sp_drain(m_pSerialPort);
  // Soft restart keeps the RP2040 alive, but a board with heavier local
  // teardown work (for example WS2812/effects state on the first board on the
  // bus) may need a little longer before it can reliably acknowledge the first
  // config frame of the next session.
  std::this_thread::sleep_for(std::chrono::milliseconds(400));
  sp_flush(m_pSerialPort, SP_BUF_INPUT);
  std::this_thread::sleep_for(std::chrono::milliseconds(250));
  return true;
}

bool RS485Comm::ResetBoards() {
  if (m_pSerialPort == NULL) {
    return false;
  }

  m_configFailed = false;
  m_configEarlyAbortLogged = false;
  m_initialConfigAckMissStreak = 0;
  memset(m_initialConfigAckMissesByBoard, 0,
         sizeof(m_initialConfigAckMissesByBoard));
  m_configEarlyAbortBoard = ppuc::v2::kNoBoard;
  m_configAckFailedBoards.clear();
  if (!SendResetFrame()) {
    return false;
  }
  std::this_thread::sleep_for(
      std::chrono::milliseconds(WAIT_FOR_IO_BOARD_RESET));
  sp_flush(m_pSerialPort, SP_BUF_BOTH);
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  return true;
}

bool RS485Comm::Connect(const char* pDevice) {
#if defined(__linux__)
  TryEnableHardwareRs485(pDevice, m_debug);
#endif

  const char* device = pDevice;
#if defined(__APPLE__)
  const std::string normalizedDevice = NormalizeSerialDevice(pDevice, m_debug);
  if (!normalizedDevice.empty()) {
    device = normalizedDevice.c_str();
  }
#endif

  m_stopRequested = false;

  if (m_debug) {
    printf("Opening serial device %s at %d baud\n", device,
           RS485_COMM_BAUD_RATE);
  }

  enum sp_return result = sp_get_port_by_name(device, &m_pSerialPort);
  if (result != SP_OK) {
    if (m_debug) {
      printf("sp_get_port_by_name failed for %s: %d\n", device, result);
    }
    return false;
  }

  result = sp_open(m_pSerialPort, SP_MODE_READ_WRITE);
  if (result != SP_OK) {
    if (m_debug) {
      printf("sp_open failed for %s: %d\n", device, result);
    }
    sp_free_port(m_pSerialPort);
    m_pSerialPort = NULL;
    return false;
  }

  sp_new_config(&m_pSerialPortConfig);
  sp_get_config(m_pSerialPort, m_pSerialPortConfig);
  if (sp_set_config_baudrate(m_pSerialPortConfig, RS485_COMM_BAUD_RATE) !=
      SP_OK) {
    if (m_debug) {
      printf("sp_set_baudrate failed\n");
    }
    sp_free_config(m_pSerialPortConfig);
    m_pSerialPortConfig = NULL;
    sp_close(m_pSerialPort);
    sp_free_port(m_pSerialPort);
    m_pSerialPort = NULL;
    return false;
  }
  if (sp_set_config_bits(m_pSerialPortConfig, 8) != SP_OK ||
      sp_set_config_parity(m_pSerialPortConfig, SP_PARITY_NONE) != SP_OK ||
      sp_set_config_stopbits(m_pSerialPortConfig, 1) != SP_OK ||
      sp_set_config_xon_xoff(m_pSerialPortConfig, SP_XONXOFF_DISABLED) !=
          SP_OK ||
      sp_set_config_flowcontrol(m_pSerialPortConfig, SP_FLOWCONTROL_NONE) !=
          SP_OK) {
    if (m_debug) {
      printf("sp_set_* serial config failed\n");
    }
    sp_free_config(m_pSerialPortConfig);
    m_pSerialPortConfig = NULL;
    sp_close(m_pSerialPort);
    sp_free_port(m_pSerialPort);
    m_pSerialPort = NULL;
    return false;
  }
  if (sp_set_config(m_pSerialPort, m_pSerialPortConfig) != SP_OK) {
    if (m_debug) {
      printf("sp_set_config failed\n");
    }
    sp_free_config(m_pSerialPortConfig);
    m_pSerialPortConfig = NULL;
    sp_close(m_pSerialPort);
    sp_free_port(m_pSerialPort);
    m_pSerialPort = NULL;
    return false;
  }
  // Apply a fully passive host-side serial state. This avoids adapters getting
  // wedged by inherited flow-control or modem-control settings between runs.
  sp_set_flowcontrol(m_pSerialPort, SP_FLOWCONTROL_NONE);
  sp_set_rts(m_pSerialPort, SP_RTS_OFF);
  sp_set_dtr(m_pSerialPort, SP_DTR_OFF);

  sp_flush(m_pSerialPort, SP_BUF_BOTH);
  // Wait before continuing.
  std::this_thread::sleep_for(std::chrono::milliseconds(200));

  m_needSessionResync = false;
  m_resyncBackoff = ppuc::ResyncBackoff();
  m_boardSuspension.Reset();
  m_epoch = 1;
  m_sequence = 0;
  m_lastOutputSequenceSent = 0;
  memset(m_activeBoards, 0, sizeof(m_activeBoards));
  m_presentBoards.clear();
  m_boardPresenceFinalized = false;
  m_configFailed = false;
  m_configEarlyAbortLogged = false;
  m_initialConfigAckMissStreak = 0;
  memset(m_initialConfigAckMissesByBoard, 0,
         sizeof(m_initialConfigAckMissesByBoard));
  m_configEarlyAbortBoard = ppuc::v2::kNoBoard;
  m_configAckFailedBoards.clear();
  {
    // The boards are restarted before they are configured, which puts every
    // GI string back to its configured colors.
    std::lock_guard<std::mutex> lock(m_giProgramMutex);
    m_giPrograms.Reset();
    m_giProgramsDue = false;
  }
  {
    // And every lamp to its configured color.
    std::lock_guard<std::mutex> lock(m_lampColorMutex);
    m_lampColors.Reset();
    m_lampColorsDue = false;
  }

  return true;
}

void RS485Comm::RegisterSwitchBoard(uint8_t number) {
  if (m_switchBoardCounter < RS485_COMM_MAX_BOARDS &&
      number < RS485_COMM_MAX_BOARDS) {
    m_switchBoards[m_switchBoardCounter] = number;
    m_switchBoardCounter++;
  }
}

bool RS485Comm::IsBoardActive(uint8_t number) const {
  return IsBoardPresent(number);
}

void RS485Comm::SetConfiguredBoards(const std::vector<uint8_t>& boards) {
  m_configuredBoards = boards;
  m_boardPresenceFinalized = false;
}

void RS485Comm::SetSwitchNumbersByBoard(
    const std::unordered_map<uint8_t, std::vector<uint16_t>>& switchesByBoard) {
  m_switchNumbersByBoard = switchesByBoard;
  RebuildSwitchOwnershipMasks();
  m_boardPresenceFinalized = false;
}

void RS485Comm::SetSkippedBoards(const std::set<uint8_t>& boards) {
  m_skippedBoards = boards;
  m_boardPresenceFinalized = false;
}

void RS485Comm::AddSkippedBoard(uint8_t board) {
  // Additive rather than replacing, because --skip-boards and a `virtual: true`
  // board in the YAML are two independent reasons for the host to own a board's
  // switches, and a machine can have both.
  m_skippedBoards.insert(board);
  m_boardPresenceFinalized = false;
}

void RS485Comm::EnsureConfiguredBoardPresenceKnown() {
  if (m_boardPresenceFinalized) {
    return;
  }

  FinalizeConfiguredBoardPresence();
}

void RS485Comm::FinalizeConfiguredBoardPresence() {
  if (m_boardPresenceFinalized) {
    return;
  }

  printf("Configured boards:");
  if (m_configuredBoards.empty()) {
    printf(" none\n");
  } else {
    for (const uint8_t board : m_configuredBoards) {
      printf(" %u", board);
    }
    printf("\n");
  }

  m_virtualSwitchBoards.clear();
  m_virtualSwitchOwnerByNumber.clear();

  for (const uint8_t board : m_configuredBoards) {
    if (m_presentBoards.find(board) != m_presentBoards.end()) {
      printf("Board %u found.\n", board);
      continue;
    }

    VirtualSwitchBoardState boardState;
    boardState.board = board;
    const auto switches = m_switchNumbersByBoard.find(board);
    if (switches != m_switchNumbersByBoard.end()) {
      boardState.switchNumbers = switches->second;
      boardState.switchStates.assign(boardState.switchNumbers.size(), 0);
      for (const uint16_t switchNumber : boardState.switchNumbers) {
        m_virtualSwitchOwnerByNumber[switchNumber] = board;
      }
    }
    m_virtualSwitchBoards[board] = boardState;

    if (m_skippedBoards.find(board) != m_skippedBoards.end()) {
      printf("Board %u skipped; virtualized with %zu switch(es).\n", board,
             boardState.switchNumbers.size());
    } else {
      printf("Board %u missing; virtualized with %zu switch(es).\n", board,
             boardState.switchNumbers.size());
    }
  }

  {
    std::vector<uint8_t> withSwitches;
    for (const auto& [board, state] : m_virtualSwitchBoards) {
      if (!state.switchNumbers.empty()) {
        withSwitches.push_back(board);
      }
    }
    std::lock_guard<std::mutex> lock(m_offChainVirtualMutex);
    m_offChainVirtual.Track(withSwitches);
  }

  m_boardPresenceFinalized = true;
}

bool RS485Comm::IsBoardPresent(uint8_t board) const {
  return m_presentBoards.find(board) != m_presentBoards.end();
}

bool RS485Comm::IsBoardVirtualized(uint8_t board) const {
  const_cast<RS485Comm*>(this)->EnsureConfiguredBoardPresenceKnown();
  return m_virtualSwitchBoards.find(board) != m_virtualSwitchBoards.end();
}

bool RS485Comm::HadConfigurationFailure() const { return m_configFailed; }

bool RS485Comm::ShouldAbortConfigurationEarly() const {
  if (m_configEarlyAbortBoard != ppuc::v2::kNoBoard) {
    return true;
  }

  return m_presentBoards.empty() &&
         m_initialConfigAckMissStreak >=
             RS485_COMM_INITIAL_CONFIG_ACK_MISS_THRESHOLD;
}

std::vector<uint8_t> RS485Comm::GetMissingConfiguredBoards() const {
  std::vector<uint8_t> missingBoards;
  missingBoards.reserve(m_configuredBoards.size());
  for (const uint8_t board : m_configuredBoards) {
    if (m_skippedBoards.find(board) != m_skippedBoards.end()) {
      continue;
    }
    if (m_presentBoards.find(board) != m_presentBoards.end()) {
      continue;
    }
    missingBoards.push_back(board);
  }
  return missingBoards;
}

void RS485Comm::SetActiveSwitchBoards(const std::vector<uint8_t>& boards,
                                      uint8_t slowPrefixCount) {
  m_switchBoardCounter = 0;
  for (const uint8_t board : boards) {
    if (m_switchBoardCounter >= RS485_COMM_MAX_BOARDS ||
        board >= RS485_COMM_MAX_BOARDS) {
      break;
    }
    m_switchBoards[m_switchBoardCounter++] = board;
  }
  // Clamp rather than trust: a prefix longer than the chain would leave the
  // fast entry point past the end of the array.
  m_slowSwitchBoardCount = slowPrefixCount > m_switchBoardCounter
                               ? m_switchBoardCounter
                               : slowPrefixCount;
  m_switchPollCycle = 0;
}

void RS485Comm::SetSlowSwitchPollDivider(uint8_t divider) {
  // 0 and 1 both mean "no skipping"; anything else would divide by zero or
  // read as "skip every cycle".
  m_slowSwitchPollDivider = divider < 1 ? 1 : divider;
}

void RS485Comm::RebuildSwitchOwnershipMasks() {
  memset(m_switchOwnershipMaskByBoard, 0, sizeof(m_switchOwnershipMaskByBoard));
  for (const auto& [board, switchNumbers] : m_switchNumbersByBoard) {
    if (board >= RS485_COMM_MAX_BOARDS) {
      continue;
    }
    for (const uint16_t switchNumber : switchNumbers) {
      const auto it = m_switchNumberToIndex.find(switchNumber);
      if (it == m_switchNumberToIndex.end()) {
        continue;
      }
      ppuc::v2::SetBitmapBit(m_switchOwnershipMaskByBoard[board], it->second,
                             true);
    }
  }
}

bool RS485Comm::SetVirtualSwitchState(uint16_t number, uint8_t state) {
  EnsureConfiguredBoardPresenceKnown();

  const auto owner = m_virtualSwitchOwnerByNumber.find(number);
  if (owner == m_virtualSwitchOwnerByNumber.end()) {
    return false;
  }

  auto boardIt = m_virtualSwitchBoards.find(owner->second);
  if (boardIt == m_virtualSwitchBoards.end()) {
    return false;
  }

  auto& boardState = boardIt->second;
  for (size_t i = 0; i < boardState.switchNumbers.size(); ++i) {
    if (boardState.switchNumbers[i] != number) {
      continue;
    }

    const uint8_t normalizedState = state == 0 ? 0 : 1;
    if (boardState.switchStates[i] == normalizedState) {
      return true;
    }

    boardState.switchStates[i] = normalizedState;
    boardState.dirty = true;
    {
      std::lock_guard<std::mutex> lock(m_offChainVirtualMutex);
      m_offChainVirtual.Changed(owner->second);
    }
    NoteSwitchActivity(number);
    {
      std::lock_guard<std::mutex> lock(m_stateMutex);
      const auto switchIt = m_switchNumberToIndex.find(number);
      if (switchIt != m_switchNumberToIndex.end() &&
          switchIt->second < ppuc::v2::kMaxSwitchBits) {
        ppuc::v2::SetBitmapBit(m_switchBitmap, switchIt->second,
                               normalizedState != 0);
      }
    }
    {
      std::lock_guard<std::mutex> lock(m_switchesQueueMutex);
      m_switches.push(new PPUCSwitchState(number, normalizedState));
    }
    return true;
  }

  return false;
}

bool RS485Comm::IsSwitchVirtualized(uint16_t number) const {
  const_cast<RS485Comm*>(this)->EnsureConfiguredBoardPresenceKnown();
  return m_virtualSwitchOwnerByNumber.find(number) !=
         m_virtualSwitchOwnerByNumber.end();
}

void RS485Comm::SetRuntimeConfig(const ppuc::v2::RuntimeConfig& config) {
  if (ppuc::v2::IsValidRuntimeConfig(config)) {
    m_runtimeConfig = config;
  }
}

void RS485Comm::SetMappings(const std::vector<uint16_t>& coils,
                            const std::vector<uint16_t>& lamps,
                            const std::vector<uint16_t>& switches) {
  m_coilIndexToNumber = coils;
  m_lampIndexToNumber = lamps;
  m_switchIndexToNumber = switches;

  m_coilNumberToIndex.clear();
  m_lampNumberToIndex.clear();
  m_switchNumberToIndex.clear();
  for (uint16_t i = 0; i < m_coilIndexToNumber.size(); ++i) {
    m_coilNumberToIndex[m_coilIndexToNumber[i]] = i;
  }
  for (uint16_t i = 0; i < m_lampIndexToNumber.size(); ++i) {
    m_lampNumberToIndex[m_lampIndexToNumber[i]] = i;
  }
  for (uint16_t i = 0; i < m_switchIndexToNumber.size(); ++i) {
    m_switchNumberToIndex[m_switchIndexToNumber[i]] = i;
  }

  RebuildSwitchOwnershipMasks();
}

void RS485Comm::SetButtonSwitchNumbers(const std::set<uint16_t>& numbers) {
  m_buttonSwitchNumbers = numbers;
}

PPUCSwitchState* RS485Comm::GetNextSwitchState() {
  PPUCSwitchState* switchState = nullptr;

  m_switchesQueueMutex.lock();

  if (!m_switches.empty()) {
    switchState = m_switches.front();
    m_switches.pop();
  }

  m_switchesQueueMutex.unlock();

  return switchState;
}

uint32_t RS485Comm::GetCleanSwitchReplyChainCount() const {
  return m_cleanSwitchReplyChainCount.load();
}

PPUCBusHealth RS485Comm::GetBusHealth() const {
  PPUCBusHealth health;
  health.switchReplyChains = m_switchReplyChainCount.load();
  health.switchReplyChainsClean = m_cleanSwitchReplyChainCount.load();
  health.switchReplyMisses = m_switchReplyMissCount.load();
  health.sessionResyncs = m_sessionResyncCount.load();
  health.sessionResyncsStarted = m_sessionResyncsStarted.load();
  health.framesLostTolerated = m_framesLostTolerated.load();
  health.staleSwitchReplies = m_staleSwitchReplies.load();
  health.switchBoardSuspensions = m_switchBoardSuspensions.load();
  health.configAckRetries = m_configAckRetryCount.load();
  health.boardsLostConfiguration = m_boardsLostConfigurationCount.load();
  health.lastBoardLostConfiguration = m_lastBoardLostConfiguration.load();
  health.configAckTimeouts = m_configAckTimeoutCount.load();
  health.serialWriteFailures =
      m_anomalies[static_cast<size_t>(Anomaly::SerialWrite)].total.load();
  health.frameCrcErrors =
      m_anomalies[static_cast<size_t>(Anomaly::FrameCrc)].total.load();
  return health;
}

bool RS485Comm::SendConfigEvent(ConfigEvent* event) {
  if (m_pSerialPort == NULL || !event) {
    delete event;
    return false;
  }

  if (ShouldAbortConfigurationEarly()) {
    delete event;
    return false;
  }

  // Wait a bit to not exceed the output buffer in case of large configurations.
  std::this_thread::sleep_for(std::chrono::milliseconds(5));

  uint8_t buffer[ppuc::v2::kConfigFrameBytes];
  ppuc::v2::BuildConfigFrame(buffer, ppuc::v2::kNoBoard, m_sequence++, m_epoch,
                             event->boardId, event->topic, event->index,
                             event->key, event->value);
  if (m_skippedBoards.find(buffer[5]) != m_skippedBoards.end()) {
    if (m_debug) {
      DebugPrintf(
          "Skipping V2 ConfigFrame for board=%u topic=%u index=%u key=%u due to forced virtualization",
          buffer[5], buffer[6], buffer[7], buffer[8]);
    }
    delete event;
    return true;
  }
  delete event;

  for (uint8_t attempt = 0; attempt < RS485_COMM_CONFIG_ACK_RETRIES; ++attempt) {
    if (attempt > 0) {
      // A repeat of a config frame the board never acknowledged.
      ++m_configAckRetryCount;
    }
    if (!WriteBytes("ConfigFrame", buffer, sizeof(buffer))) {
      return false;
    }

    if (m_debug) {
      DebugPrintf(
          "Sent V2 ConfigFrame board=%u topic=%u index=%u key=%u seq=%u attempt=%u",
          buffer[5], buffer[6], buffer[7], buffer[8], buffer[3],
          static_cast<unsigned>(attempt + 1));
    }

    if (ReceiveConfigAck(buffer[5], buffer[6], buffer[7], buffer[8])) {
      m_initialConfigAckMissStreak = 0;
      if (buffer[5] < RS485_COMM_MAX_BOARDS) {
        m_initialConfigAckMissesByBoard[buffer[5]] = 0;
      }
      m_presentBoards.insert(buffer[5]);
      if (buffer[5] < RS485_COMM_MAX_BOARDS) {
        m_activeBoards[buffer[5]] = true;
      }
      return true;
    }

    sp_flush(m_pSerialPort, SP_BUF_INPUT);
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }

  ReportAnomaly(Anomaly::ConfigAck, "Missing V2 config ack: board=%u topic=%u index=%u key=%u",
              buffer[5], buffer[6], buffer[7], buffer[8]);
  m_configFailed = true;
  if (m_presentBoards.empty() &&
      m_initialConfigAckMissStreak <
          RS485_COMM_INITIAL_CONFIG_ACK_MISS_THRESHOLD) {
    ++m_initialConfigAckMissStreak;
  }
  if (buffer[5] < RS485_COMM_MAX_BOARDS &&
      m_initialConfigAckMissesByBoard[buffer[5]] <
          RS485_COMM_INITIAL_CONFIG_ACK_MISS_THRESHOLD) {
    ++m_initialConfigAckMissesByBoard[buffer[5]];
    if (m_presentBoards.find(buffer[5]) == m_presentBoards.end() &&
        m_initialConfigAckMissesByBoard[buffer[5]] >=
            RS485_COMM_INITIAL_CONFIG_ACK_MISS_THRESHOLD) {
      m_configEarlyAbortBoard = buffer[5];
    }
  }
  m_configAckFailedBoards.insert(buffer[5]);
  if (!m_configEarlyAbortLogged && ShouldAbortConfigurationEarly()) {
    if (m_configEarlyAbortBoard != ppuc::v2::kNoBoard) {
      printf(
          "PPUC: board %u missed its first %u config ACKs; aborting startup attempt early.\n",
          static_cast<unsigned>(m_configEarlyAbortBoard),
          static_cast<unsigned>(RS485_COMM_INITIAL_CONFIG_ACK_MISS_THRESHOLD));
    } else {
      printf(
          "PPUC: the first %u config frames received no ACKs; aborting startup attempt early.\n",
          static_cast<unsigned>(RS485_COMM_INITIAL_CONFIG_ACK_MISS_THRESHOLD));
    }
    m_configEarlyAbortLogged = true;
  }
  return false;
}

bool RS485Comm::ReceiveConfigAck(uint8_t boardId, uint8_t topic, uint8_t index,
                                 uint8_t key) {
  if (m_pSerialPort == NULL) {
    return false;
  }

  auto start = std::chrono::steady_clock::now();
  uint8_t header[ppuc::v2::kHeaderBytes];
  uint8_t buffer[ppuc::v2::kConfigAckFrameBytes];
  auto readExact = [this](uint8_t* dst, size_t bytes) -> bool {
    // libserialport may return fewer bytes than requested even with the
    // blocking API. During Linux board configuration that caused partial
    // config-ack frames to be parsed as failures, forcing retries.
    size_t totalRead = 0;
    while (totalRead < bytes) {
      const int read = sp_blocking_read(
          m_pSerialPort, dst + totalRead, bytes - totalRead,
          RS485_COMM_SERIAL_READ_TIMEOUT);
      if (read <= 0) {
        if (m_debug) {
          DebugPrintf("Timed out reading V2 config ack bytes (%zu/%zu read)",
                      totalRead, bytes);
        }
        return false;
      }
      totalRead += static_cast<size_t>(read);
    }
    return true;
  };

  while ((std::chrono::duration_cast<std::chrono::microseconds>(
              std::chrono::steady_clock::now() - start))
             .count() < RS485_COMM_CONFIG_ACK_TIMEOUT_US) {
    if ((int)sp_input_waiting(m_pSerialPort) <= 0) {
      continue;
    }

    if (!readExact(&header[0], 1)) {
      continue;
    }
    if (header[0] != ppuc::v2::kSyncByte) {
      continue;
    }

    if (!readExact(&header[1], ppuc::v2::kHeaderBytes - 1)) {
      continue;
    }
    const ppuc::v2::FrameType frameType = ppuc::v2::ExtractType(header[1]);
    if (frameType != ppuc::v2::kFrameConfigAck) {
      size_t payloadBytes = 0;
      switch (frameType) {
        case ppuc::v2::kFrameSetup:
          payloadBytes = ppuc::v2::kSetupPayloadBytes;
          break;
        case ppuc::v2::kFrameMapping:
          payloadBytes = ppuc::v2::kMappingPayloadBytes;
          break;
        case ppuc::v2::kFrameConfig:
          payloadBytes = ppuc::v2::kConfigPayloadBytes;
          break;
        case ppuc::v2::kFrameRestart:
        case ppuc::v2::kFrameReset:
        case ppuc::v2::kFrameHeartbeat:
        case ppuc::v2::kFrameError:
          payloadBytes = 0;
          break;
        default:
          return false;
      }
      uint8_t discard[ppuc::v2::kHeaderBytes + ppuc::v2::kConfigPayloadBytes +
                      ppuc::v2::kCrcBytes];
      if (payloadBytes + ppuc::v2::kCrcBytes > sizeof(discard)) {
        return false;
      }
      // Config startup is synchronous, but stale bytes from an earlier frame
      // can still appear here. Drain the full frame before looking for the ack.
      if (!readExact(discard, payloadBytes + ppuc::v2::kCrcBytes)) {
        continue;
      }
      continue;
    }

    memcpy(buffer, header, ppuc::v2::kHeaderBytes);
    if (!readExact(&buffer[ppuc::v2::kHeaderBytes],
                   ppuc::v2::kConfigAckPayloadBytes + ppuc::v2::kCrcBytes)) {
      continue;
    }

    const uint16_t receivedCrc =
        (static_cast<uint16_t>(buffer[ppuc::v2::kConfigAckFrameBytes - 2]) << 8) |
        static_cast<uint16_t>(buffer[ppuc::v2::kConfigAckFrameBytes - 1]);
    const uint16_t calculatedCrc = ppuc::v2::Crc16Ccitt(
        buffer, ppuc::v2::kHeaderBytes + ppuc::v2::kConfigAckPayloadBytes);
    if (receivedCrc != calculatedCrc) {
      ReportAnomaly(Anomaly::FrameCrc, "Invalid V2 config ack CRC: got=%04X expected=%04X",
                  receivedCrc, calculatedCrc);
      continue;
    }

    if (buffer[5] != boardId || buffer[6] != topic || buffer[7] != index ||
        buffer[8] != key) {
      ReportAnomaly(Anomaly::ConfigAck, "Unexpected V2 config ack: board=%u topic=%u index=%u key=%u",
                  buffer[5], buffer[6], buffer[7], buffer[8]);
      continue;
    }

    if (buffer[9] != ppuc::v2::kConfigAckAccepted) {
      ReportAnomaly(Anomaly::ConfigAck,
          "Rejected V2 config ack: board=%u topic=%u index=%u key=%u status=%u",
          boardId, topic, index, key, buffer[9]);
      return false;
    }

    return true;
  }

  // Every attempt spent without an acknowledgement.
  ++m_configAckTimeoutCount;
  return false;
}

bool RS485Comm::SendSetupFrame() {
  if (m_pSerialPort == NULL ||
      !ppuc::v2::IsValidRuntimeConfig(m_runtimeConfig)) {
    return false;
  }

  uint8_t buffer[ppuc::v2::kSetupFrameBytes];
  ppuc::v2::BuildSetupFrame(buffer, ppuc::v2::kNoBoard, m_sequence++, m_epoch,
                            m_runtimeConfig);

  if (WriteBytes("SetupFrame", buffer, sizeof(buffer))) {
    if (m_debug) {
      DebugPrintf("Sent V2 SetupFrame coil=%u lamp=%u switch=%u seq=%u",
                  m_runtimeConfig.coilBits, m_runtimeConfig.lampBits,
                  m_runtimeConfig.switchBits, buffer[3]);
    }
    return true;
  }

  return false;
}

uint8_t RS485Comm::SwitchChainEntryIndex(uint8_t slowCount, uint8_t boardCount,
                                         uint8_t divider, uint32_t cycle) {
  // The chain is a linked list configured onto the boards, so entering it late
  // is free: the boards ahead of the entry point simply are not addressed and
  // stay silent. That only works for a prefix, which is why the slow boards are
  // sorted to the front when the chain is built.
  //
  // Skipping is never lossy. A board queues a full switch snapshot per
  // transition and a reply drains one, so a press that happens between two
  // polls is delivered late rather than dropped - it is the reason this is
  // worth doing at all.
  if (slowCount == 0 || slowCount >= boardCount) {
    // Nothing to skip, or nothing would be left to poll if we did. A machine
    // whose only polled board is the slow one still gets polled every cycle;
    // there is no latency to protect by skipping it.
    return 0;
  }
  if (divider <= 1 || (cycle % divider) == 0) {
    return 0;
  }
  return slowCount;
}

void RS485Comm::ReportUnmappedDevice(DeviceDomain domain, uint16_t number) {
  // A number nothing maps is a configuration fault, not a bus fault: the game
  // drives a device the YAML never assigned to a board, so the output is dead
  // and nothing anywhere says so. It used to be dropped in silence, which
  // makes a mistyped number in a config indistinguishable from a broken lamp.
  //
  // Reported per number rather than per kind, because which number it is *is*
  // the diagnosis; the anomaly rate limiter would show one and hide the rest.
  // Each is named once for the life of the session - the ROM will address it
  // again on the very next frame.
  {
    std::lock_guard<std::mutex> lock(m_unmappedDeviceMutex);
    const uint32_t key = (static_cast<uint32_t>(domain) << 16) |
                         static_cast<uint32_t>(number);
    if (m_reportedUnmappedDevices.count(key) > 0) {
      return;
    }
    if (m_reportedUnmappedDevices.size() >= kMaxReportedUnmappedDevices) {
      if (m_unmappedDeviceListFull) {
        return;
      }
      m_unmappedDeviceListFull = true;
      ReportAnomalyOnce(Anomaly::UnmappedDevice,
                        "More than %zu unmapped device numbers; further ones "
                        "are not reported. The configuration and the ROM "
                        "disagree about far more than a typo.",
                        kMaxReportedUnmappedDevices);
      return;
    }
    m_reportedUnmappedDevices.insert(key);
  }

  const char* kind = domain == DeviceDomain::Coil   ? "coil"
                     : domain == DeviceDomain::Lamp ? "lamp"
                                                    : "GI string";
  ReportAnomalyOnce(Anomaly::UnmappedDevice,
                    "%s %u is not mapped to any board; it will never do "
                    "anything. Check the number against the game configuration.",
                    kind, static_cast<unsigned>(number));
}

void RS485Comm::ReceiveSwitchStateChain(uint8_t firstBoard) {
  uint8_t expected = firstBoard;
  uint8_t next = ppuc::v2::kNoBoard;
  bool hadState = false;
  uint8_t hops = 0;
  bool success = true;
  // Whether `expected` got its token from a frame the host sent, the poll
  // frame or one sent to pass a board over, rather than from the board before
  // it. See SwitchReplyIsStale().
  bool tokenFromHost = true;

  // Hands the token to the board after `board` with a fresh poll frame, for
  // when `board` did not answer or is suspended. Returns false at the end of
  // the chain or if the frame could not be sent.
  auto passOver = [this, &expected, &tokenFromHost](uint8_t board) -> bool {
    const uint8_t after = GetLogicalNextSwitchBoard(board);
    if (after == ppuc::v2::kNoBoard) {
      return false;
    }
    if (!SendOutputStateFrame(after)) {
      return false;
    }
    expected = after;
    tokenFromHost = true;
    return true;
  };

  while (expected != ppuc::v2::kNoBoard && hops++ < RS485_COMM_MAX_BOARDS) {
    if (m_virtualSwitchBoards.find(expected) != m_virtualSwitchBoards.end()) {
      next = GetLogicalNextSwitchBoard(expected);
      if (!SendVirtualSwitchReply(expected, next, &hadState)) {
        success = false;
        break;
      }
      expected = next;
      tokenFromHost = false;
      continue;
    }

    const auto now = std::chrono::steady_clock::now();
    if (!m_boardSuspension.ShouldWait(expected, now) &&
        !BoardStartsAnswering()) {
      // Suspended and no probe due: do not wait out its window again.
      if (!passOver(expected)) {
        break;
      }
      continue;
    }

    if (!ReceiveSwitchStateFrame(expected, &next, &hadState, tokenFromHost)) {
      success = false;
      // Boards behind it may still be answering: they heard its token even
      // though the host could not read it. Their replies must not be waiting
      // in the buffer when the token moves on.
      DrainInputUntilQuiet();
      // Only a board that sent nothing at all for the whole window. One whose
      // reply arrived garbled is alive: passed over while it still answers
      // the token, it would collide with the host every chain.
      if (m_lastReplyWasSilent && m_boardSuspension.NoteMiss(expected, now)) {
        ++m_switchBoardSuspensions;
        ReportAnomaly(Anomaly::BoardSuspended,
                      "Board %u missed %u switch tokens in a row; it is now "
                      "passed over and asked once per %lld ms until it "
                      "answers",
                      expected,
                      static_cast<unsigned>(
                          ppuc::SwitchBoardSuspension::kMissesToSuspend),
                      static_cast<long long>(
                          ppuc::SwitchBoardSuspension::kProbeInterval.count()));
        // It may be silent because it is in another session, which only a
        // resync puts right. ResyncBackoff keeps that from repeating.
        m_needSessionResync = true;
      }
      // The boards after it were not polled because of it. They still are.
      if (!passOver(expected)) {
        break;
      }
      continue;
    }

    if (m_boardSuspension.NoteAnswer(expected)) {
      ReportAnomaly(Anomaly::BoardSuspended, "Board %u answers again",
                    expected);
    }
    expected = next;
    tokenFromHost = false;
  }

  ++m_switchReplyChainCount;
  if (success) {
    m_switchReplyMisses = 0;
    ++m_cleanSwitchReplyChainCount;
  } else {
    ++m_switchReplyMisses;
    ++m_switchReplyMissCount;
    ReportAnomaly(Anomaly::SwitchChainMiss,
                  "Missed V2 switch reply chain %u time(s)", m_switchReplyMisses);
    // The boards that never got their turn have not reported since before the
    // chain broke, so treat the whole chain's state as suspect and refresh it.
    RequestSwitchRefresh();
    if (m_switchReplyMisses >= RS485_COMM_SWITCH_REPLY_MISS_THRESHOLD) {
      ++m_sessionResyncCount;
      m_needSessionResync = true;
    }
  }
}

// Whether a reply starts arriving within a short guard, without consuming
// it. Before a suspended board is passed over: if it answers after all, the
// host reads it rather than transmitting over it.
bool RS485Comm::BoardStartsAnswering() {
  if (m_pSerialPort == NULL) {
    return false;
  }
  const auto until = std::chrono::steady_clock::now() +
                     std::chrono::microseconds(RS485_COMM_SUSPENDED_BOARD_GUARD_US);
  while (std::chrono::steady_clock::now() < until) {
    if (sp_input_waiting(m_pSerialPort) > 0) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::microseconds(200));
  }
  return sp_input_waiting(m_pSerialPort) > 0;
}

// Reads and throws away whatever is still arriving, until the line has been
// quiet for a couple of byte times, then flushes. Bounded: a line that never
// goes quiet is noise, and the chain after this one will say so.
void RS485Comm::DrainInputUntilQuiet() {
  if (m_pSerialPort == NULL) {
    return;
  }
  constexpr unsigned kQuietMs = 2;
  constexpr auto kMaxDrain = std::chrono::milliseconds(20);
  const auto start = std::chrono::steady_clock::now();
  uint8_t scratch[64];
  while (std::chrono::steady_clock::now() - start < kMaxDrain) {
    if (sp_blocking_read(m_pSerialPort, scratch, sizeof(scratch), kQuietMs) <=
        0) {
      break;
    }
  }
  sp_flush(m_pSerialPort, SP_BUF_INPUT);
}

uint8_t RS485Comm::GetLogicalNextSwitchBoard(uint8_t board) const {
  for (uint8_t i = 0; i < m_switchBoardCounter; ++i) {
    if (m_switchBoards[i] != board) {
      continue;
    }
    if (i + 1 < m_switchBoardCounter) {
      return m_switchBoards[i + 1];
    }
    return ppuc::v2::kNoBoard;
  }

  return ppuc::v2::kNoBoard;
}

bool RS485Comm::SendVirtualSwitchReply(uint8_t board, uint8_t nextBoard,
                                       bool* outHadState, bool forceState,
                                       bool replyDelay) {
  auto boardIt = m_virtualSwitchBoards.find(board);
  if (boardIt == m_virtualSwitchBoards.end() || m_pSerialPort == NULL ||
      !ppuc::v2::IsValidRuntimeConfig(m_runtimeConfig)) {
    return false;
  }

  auto& boardState = boardIt->second;
  const bool sendState = boardState.dirty || forceState;
  if (outHadState) {
    *outHadState = sendState;
  }

  const size_t switchBytes = ppuc::v2::BitsToBytes(m_runtimeConfig.switchBits);
  const size_t payloadBytes =
      sendState ? ppuc::v2::SwitchPayloadBytes(m_runtimeConfig)
                : ppuc::v2::SwitchNoChangePayloadBytes();
  const size_t frameBytes =
      ppuc::v2::kHeaderBytes + payloadBytes + ppuc::v2::kCrcBytes;
  uint8_t buffer[ppuc::v2::kHeaderBytes + ppuc::v2::kSwitchStatusBytes +
                 ppuc::v2::kMaxSwitchBytes + ppuc::v2::kCrcBytes];

  // Copy the bitmap under the lock, then build outside it. This preserves the
  // original locking exactly - m_stateMutex is taken only for a state reply and
  // only for the duration of the copy - which matters on the switch-reply path
  // where hold time is timing sensitive.
  uint8_t switchCopy[ppuc::v2::kMaxSwitchBytes];
  if (sendState) {
    std::lock_guard<std::mutex> lock(m_stateMutex);
    memcpy(switchCopy, m_switchBitmap, switchBytes);
  }

  ppuc::v2::BuildSwitchReplyFrame(
      buffer, sendState, nextBoard, m_lastOutputSequenceSent, m_epoch, m_epoch,
      m_lastOutputSequenceSent, ppuc::v2::kStatusInSync, switchCopy,
      switchBytes);

  if (m_debug) {
    DebugPrintf("Sent virtual V2 switch %s frame for board token %u -> %u",
                sendState ? "state" : "no-change", board, nextBoard);
  }

  if (replyDelay && m_switchReplyDelayUs > 0) {
    std::this_thread::sleep_for(
        std::chrono::microseconds(m_switchReplyDelayUs));
  }

  if (!WriteBytes(sendState ? "VirtualSwitchStateFrame"
                            : "VirtualSwitchNoChangeFrame",
                  buffer, frameBytes)) {
    return false;
  }

  boardState.dirty = false;
  return true;
}

bool RS485Comm::ResyncSession() {
  ++m_sessionResyncsStarted;
  // 0 is the epoch a board starts in after power-on, before any setup. A
  // session in it would look to a freshly restarted board like its own.
  ++m_epoch;
  if (m_epoch == 0) {
    m_epoch = 1;
  }
  ReportAnomaly(Anomaly::SessionResync, "Starting V2 session resync epoch=%u",
                m_epoch);
  m_resyncBackoff.Note(std::chrono::steady_clock::now());
  if (m_resyncBackoff.Level() > 0) {
    ReportAnomaly(Anomaly::SessionResync,
                  "The last resync did not help; the next waits %lld ms",
                  static_cast<long long>(m_resyncBackoff.Delay().count()));
  }
  if (!SendSetupFrame()) {
    return false;
  }
  // Shorter than at startup: see RS485_COMM_RESYNC_SETUP_SETTLE_MS. It used
  // to be the startup sequence, about 0.9 s on Dirty Harry with 5 ms per
  // mapping frame, while the code said 0.4 s.
  std::this_thread::sleep_for(
      std::chrono::milliseconds(RS485_COMM_RESYNC_SETUP_SETTLE_MS));
  if (!SendMappingFrames(RS485_COMM_RESYNC_MAPPING_SPACING_US)) {
    return false;
  }
  // Drop any stale switch replies that were still in flight from the previous
  // epoch before the runtime loop starts polling again.
  sp_flush(m_pSerialPort, SP_BUF_INPUT);
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  // The snapshots queued while nothing went out would follow each other at
  // wire speed, a few milliseconds apart: lamps replaying the frozen stretch,
  // coils firing late and short. The boards switched every coil off at the
  // setup frame, so the current state is all they need; a pulse that came and
  // went meanwhile still goes out, carried by the coil holdover.
  ClearQueuedOutputSnapshots();
  m_needSessionResync = false;
  m_nextSwitchPollAt =
      std::chrono::steady_clock::now() +
      std::chrono::milliseconds(RS485_COMM_RESYNC_POLL_HOLD_MS);
  // A trigger from the old epoch was dropped by the boards; the flipper
  // enable goes out again in the new one.
  m_flipperEnableDue = true;
  // And a fast-flip switched off.
  {
    std::lock_guard<std::mutex> lock(m_fastFlipMutex);
    m_fastFlips.MarkResendDue();
  }
  // And the switches of a virtual board outside the chain.
  {
    std::lock_guard<std::mutex> lock(m_offChainVirtualMutex);
    m_offChainVirtual.MarkResendDue();
  }
  // So was a GI program. A board that has it already keeps it running.
  {
    std::lock_guard<std::mutex> lock(m_giProgramMutex);
    m_giPrograms.MarkSentDue();
    m_giProgramsDue = m_giPrograms.AnyDue();
  }
  // And a lamp color.
  {
    std::lock_guard<std::mutex> lock(m_lampColorMutex);
    m_lampColors.MarkSentDue();
    m_lampColorsDue = m_lampColors.AnyDue();
  }
  return true;
}

bool RS485Comm::SendResetFrame() {
  if (m_pSerialPort == NULL) {
    return false;
  }

  uint8_t buffer[ppuc::v2::kResetFrameBytes];
  ppuc::v2::BuildBareFrame(buffer, ppuc::v2::kFrameReset, ppuc::v2::kFlagNone,
                           ppuc::v2::kNoBoard, m_sequence++, m_epoch);

  if (WriteBytes("ResetFrame", buffer, sizeof(buffer))) {
    if (m_debug) {
      DebugPrintf("Sent V2 ResetFrame seq=%u", buffer[3]);
    }
    return true;
  }

  return false;
}

bool RS485Comm::SendRestartFrame() {
  if (m_pSerialPort == NULL) {
    return false;
  }

  uint8_t buffer[ppuc::v2::kRestartFrameBytes];
  ppuc::v2::BuildBareFrame(buffer, ppuc::v2::kFrameRestart,
                           ppuc::v2::kFlagNone, ppuc::v2::kNoBoard,
                           m_sequence++, m_epoch);

  if (WriteBytes("RestartFrame", buffer, sizeof(buffer))) {
    if (m_debug) {
      DebugPrintf("Sent V2 RestartFrame seq=%u", buffer[3]);
    }
    return true;
  }

  return false;
}

void RS485Comm::SettleBusBeforeAdmin() {
  if (m_pSerialPort == NULL) {
    return;
  }

  // Configuration ends when the last ack is parsed, not when the last board
  // stops driving the line. Whatever is still in flight arrives after the
  // input flush an admin query does, and a trailing byte that happens to be
  // the sync byte starts a frame hunt that can never complete - the query
  // spends its whole window on a frame that was never sent.
  //
  // The cost falls on whichever admin exchange happens to go first. That was
  // visible as "the version query is unreliable": running any other admin
  // exchange ahead of it made the version query succeed every time and moved
  // the failure onto the new first exchange instead.
  //
  // Waiting out the tail once, before the first query, is cheaper than paying
  // for it with a retry on every caller.
  std::this_thread::sleep_for(
      std::chrono::milliseconds(RS485_COMM_ADMIN_SETTLE_MS));
  sp_flush(m_pSerialPort, SP_BUF_INPUT);
}

PPUCBoardVersion RS485Comm::QueryBoardVersion(uint8_t board,
                                              uint32_t timeoutMs) {
  AdminPortLock portLock(this);
  PPUCBoardVersion result;
  result.board = board;
  if (m_pSerialPort == NULL || !ppuc::v2::IsValidBoard(board)) {
    return result;
  }

  uint8_t frame[ppuc::v2::kAdminFrameBytes];

  for (uint8_t attempt = 0; attempt < RS485_COMM_VERSION_QUERY_ATTEMPTS;
       ++attempt) {
    // Anything still in flight would be read as the reply. On a retry that
    // includes the previous attempt's reply, if it arrived after the deadline.
    sp_flush(m_pSerialPort, SP_BUF_INPUT);

    uint8_t query[ppuc::v2::kAdminFrameBytes];
    ppuc::v2::BuildVersionQueryFrame(query, board, m_sequence++, m_epoch);
    if (!WriteBytes("AdminVersionQuery", query, sizeof(query))) {
      return result;
    }

    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(timeoutMs);

    while (std::chrono::steady_clock::now() < deadline) {
      // Hunt for sync, then read the rest of a fixed-size admin frame. A board
      // that is mid-boot can emit anything, so nothing here assumes the first
      // byte seen is ours.
      uint8_t byte = 0;
      if (sp_blocking_read(m_pSerialPort, &byte, 1, 5) <= 0) {
        continue;
      }
      if (byte != ppuc::v2::kSyncByte) {
        continue;
      }
      frame[0] = byte;
      // Bound frame assembly separately from the query. A byte that merely
      // looks like sync - the tail of a config ack still arriving when the
      // input buffer was flushed - must not cost the whole attempt, or the
      // real reply is never looked for. Long enough to cover a USB adapter
      // splitting one frame across packets, short enough to leave time to
      // resync.
      const auto frameDeadline =
          std::min(deadline, std::chrono::steady_clock::now() +
                                 std::chrono::milliseconds(
                                     RS485_COMM_ADMIN_FRAME_ASSEMBLY_MS));

      size_t got = 1;
      bool complete = true;
      while (got < sizeof(frame)) {
        const int read = sp_blocking_read(m_pSerialPort, &frame[got],
                                          sizeof(frame) - got,
                                          RS485_COMM_SERIAL_READ_TIMEOUT);
        if (read > 0) {
          got += static_cast<size_t>(read);
          continue;
        }
        // A short read is not an absent reply. libserialport returns fewer
        // bytes than asked for even on the blocking API - ReceiveConfigAck
        // carries the same note - and a USB adapter's latency timer can split
        // one frame across two packets. Giving up on the first short read threw
        // away the bytes already taken and left the sync hunt stranded in the
        // middle of the frame it wanted, so the reply could never be recovered.
        // That is why a board answering everything else still reported no
        // firmware version, and why which board lost was stable across runs.
        if (std::chrono::steady_clock::now() >= frameDeadline) {
          complete = false;
          break;
        }
      }
      if (!complete) {
        continue;
      }

      if (ppuc::v2::ExtractType(frame[1]) != ppuc::v2::kFrameAdmin) {
        continue;
      }
      if (!ppuc::v2::VerifyCrc(frame, sizeof(frame))) {
        ReportAnomaly(Anomaly::FrameCrc,
                      "Invalid admin frame CRC while querying board %u", board);
        continue;
      }

      uint8_t command = 0;
      uint8_t reportedBoard = 0;
      uint8_t data[ppuc::v2::kAdminDataBytes] = {0};
      ppuc::v2::ReadAdminPayload(&frame[ppuc::v2::kHeaderBytes], command,
                                 reportedBoard, data);
      if (command != ppuc::v2::kAdminVersionReport || reportedBoard != board) {
        continue;
      }

      result.responded = true;
      result.firmwareMajor = data[ppuc::v2::kAdminVersionFirmwareMajor];
      result.firmwareMinor = data[ppuc::v2::kAdminVersionFirmwareMinor];
      result.firmwarePatch = data[ppuc::v2::kAdminVersionFirmwarePatch];
      result.adminProtocolMajor = data[ppuc::v2::kAdminVersionProtocolMajor];
      result.adminProtocolMinor = data[ppuc::v2::kAdminVersionProtocolMinor];
      result.capabilities = data[ppuc::v2::kAdminVersionCapabilities];
      result.boardType = data[ppuc::v2::kAdminVersionBoardType];
      result.buildId = ppuc::v2::ReadU32(&data[ppuc::v2::kAdminVersionBuildId]);
      return result;
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }

  return result;
}

PPUCBoardStats RS485Comm::QueryBoardStats(uint8_t board, uint32_t timeoutMs) {
  AdminPortLock portLock(this);
  PPUCBoardStats result;
  result.board = board;
  if (m_pSerialPort == NULL || !ppuc::v2::IsValidBoard(board)) {
    return result;
  }

  uint8_t frame[ppuc::v2::kStatsReportFrameBytes];

  for (uint8_t attempt = 0; attempt < RS485_COMM_VERSION_QUERY_ATTEMPTS;
       ++attempt) {
    sp_flush(m_pSerialPort, SP_BUF_INPUT);

    uint8_t query[ppuc::v2::kStatsQueryFrameBytes];
    ppuc::v2::BuildStatsQueryFrame(query, board, m_sequence++, m_epoch);
    if (!WriteBytes("AdminStatsQuery", query, sizeof(query))) {
      return result;
    }

    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(timeoutMs);

    while (std::chrono::steady_clock::now() < deadline) {
      uint8_t byte = 0;
      if (sp_blocking_read(m_pSerialPort, &byte, 1, 5) <= 0) {
        continue;
      }
      if (byte != ppuc::v2::kSyncByte) {
        continue;
      }
      frame[0] = byte;

      const auto frameDeadline =
          std::min(deadline, std::chrono::steady_clock::now() +
                                 std::chrono::milliseconds(
                                     RS485_COMM_ADMIN_FRAME_ASSEMBLY_MS));
      size_t got = 1;
      bool complete = true;
      while (got < sizeof(frame)) {
        const int read = sp_blocking_read(m_pSerialPort, &frame[got],
                                          sizeof(frame) - got,
                                          RS485_COMM_SERIAL_READ_TIMEOUT);
        if (read > 0) {
          got += static_cast<size_t>(read);
          continue;
        }
        if (std::chrono::steady_clock::now() >= frameDeadline) {
          complete = false;
          break;
        }
      }
      if (!complete) {
        continue;
      }
      if (ppuc::v2::ExtractType(frame[1]) != ppuc::v2::kFrameAdmin) {
        continue;
      }
      if (!ppuc::v2::VerifyCrc(frame, sizeof(frame))) {
        continue;
      }

      const uint8_t* payload = &frame[ppuc::v2::kHeaderBytes];
      if (payload[0] != ppuc::v2::kAdminStatsReport || payload[1] != board) {
        continue;
      }
      ppuc::v2::ReadStatsReport(payload, result.rxFrames, result.rxCrcFail,
                                result.rawBytes, result.txFrames,
                                result.selected, result.versionQueries,
                                result.versionReplies,
                                result.highPowerGate);
      result.resetCause = ppuc::v2::StatsResetCause(result.highPowerGate);
      result.highPowerGate &= 0x00FFFFFFu;
      result.responded = true;
      return result;
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }

  return result;
}

PPUCBoardDiagnostics RS485Comm::QueryBoardDiagnostics(uint8_t board,
                                                       uint32_t timeoutMs) {
  static_assert(ppuc::v2::kDiagnosticsFieldCount <=
                    sizeof(PPUCBoardDiagnostics::values) / sizeof(uint32_t),
                "PPUCBoardDiagnostics::values is too small");
  AdminPortLock portLock(this);
  PPUCBoardDiagnostics result;
  result.board = board;
  if (m_pSerialPort == NULL || !ppuc::v2::IsValidBoard(board)) {
    return result;
  }

  sp_flush(m_pSerialPort, SP_BUF_INPUT);
  uint8_t query[ppuc::v2::kDiagnosticsQueryFrameBytes];
  ppuc::v2::BuildDiagnosticsQueryFrame(query, board, m_sequence++, m_epoch);
  if (!WriteBytes("AdminDiagnosticsQuery", query, sizeof(query))) {
    return result;
  }

  uint8_t frame[ppuc::v2::kDiagnosticsReportFrameBytes];
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
  while (std::chrono::steady_clock::now() < deadline) {
    uint8_t byte = 0;
    if (sp_blocking_read(m_pSerialPort, &byte, 1, 5) <= 0 ||
        byte != ppuc::v2::kSyncByte) {
      continue;
    }
    frame[0] = byte;
    const auto frameDeadline =
        std::min(deadline, std::chrono::steady_clock::now() +
                               std::chrono::milliseconds(
                                   RS485_COMM_ADMIN_FRAME_ASSEMBLY_MS));
    size_t got = 1;
    while (got < sizeof(frame) &&
           std::chrono::steady_clock::now() < frameDeadline) {
      const int read = sp_blocking_read(m_pSerialPort, &frame[got],
                                        sizeof(frame) - got,
                                        RS485_COMM_SERIAL_READ_TIMEOUT);
      if (read > 0) {
        got += static_cast<size_t>(read);
      }
    }
    if (got < sizeof(frame) ||
        ppuc::v2::ExtractType(frame[1]) != ppuc::v2::kFrameAdmin ||
        !ppuc::v2::VerifyCrc(frame, sizeof(frame))) {
      continue;
    }
    const uint8_t* payload = &frame[ppuc::v2::kHeaderBytes];
    if (payload[0] != ppuc::v2::kAdminDiagnosticsReport ||
        payload[1] != board) {
      continue;
    }
    uint32_t values[ppuc::v2::kDiagnosticsFieldCount];
    ppuc::v2::ReadDiagnosticsReport(payload, values);
    for (size_t i = 0; i < ppuc::v2::kDiagnosticsFieldCount; ++i) {
      result.values[i] = values[i];
    }
    result.count = ppuc::v2::kDiagnosticsFieldCount;
    result.responded = true;
    return result;
  }
  return result;
}

bool RS485Comm::AwaitAdminReply(uint8_t board, uint8_t expectedCommand,
                                uint8_t* status, uint32_t* offset,
                                uint32_t timeoutMs) {
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(timeoutMs);
  uint8_t frame[ppuc::v2::kUpdateAckFrameBytes];

  while (std::chrono::steady_clock::now() < deadline) {
    uint8_t byte = 0;
    if (sp_blocking_read(m_pSerialPort, &byte, 1, 5) <= 0) {
      continue;
    }
    if (byte != ppuc::v2::kSyncByte) {
      continue;
    }
    frame[0] = byte;

    // Bounded separately from the reply window, as in QueryBoardVersion: a
    // short read is not an absent ack, and a byte that merely looks like sync
    // must not cost the whole wait.
    const auto frameDeadline =
        std::min(deadline, std::chrono::steady_clock::now() +
                               std::chrono::milliseconds(
                                   RS485_COMM_ADMIN_FRAME_ASSEMBLY_MS));
    size_t got = 1;
    bool complete = true;
    while (got < sizeof(frame)) {
      const int read =
          sp_blocking_read(m_pSerialPort, &frame[got], sizeof(frame) - got,
                           RS485_COMM_SERIAL_READ_TIMEOUT);
      if (read > 0) {
        got += static_cast<size_t>(read);
        continue;
      }
      if (std::chrono::steady_clock::now() >= frameDeadline) {
        complete = false;
        break;
      }
    }
    if (!complete || ppuc::v2::ExtractType(frame[1]) != ppuc::v2::kFrameAdmin) {
      continue;
    }
    if (!ppuc::v2::VerifyCrc(frame, sizeof(frame))) {
      ReportAnomaly(Anomaly::FrameCrc, "Invalid admin ack CRC from board %u",
                    board);
      continue;
    }

    const uint8_t* payload = &frame[ppuc::v2::kHeaderBytes];
    if (payload[0] != expectedCommand || payload[1] != board) {
      continue;
    }
    ppuc::v2::ReadUpdateAck(payload, *status, *offset);
    return true;
  }
  return false;
}

PPUCFirmwareUpdateResult RS485Comm::UpdateBoardFirmware(
    uint8_t board, uint8_t imageBoardType, const uint8_t* image,
    size_t imageBytes, PPUC_FirmwareProgressCallback progress,
    void* progressUserData) {
  // Held for the whole transfer: a poll pass landing between a chunk and its
  // ack would eat the ack and fail the update. QueryBoardVersion() below takes
  // it recursively, hence the recursive mutex.
  AdminPortLock portLock(this);
  PPUCFirmwareUpdateResult result;
  result.board = board;

  if (m_pSerialPort == NULL || image == nullptr || imageBytes == 0) {
    result.error = "no image or no serial port";
    return result;
  }

  // Confirm what is on the other end immediately before writing to it. The
  // caller has already matched image to board, but that decision was made
  // against a version report taken earlier, and this is the last moment at
  // which a mismatch costs nothing.
  const PPUCBoardVersion current = QueryBoardVersion(board);
  if (!current.responded) {
    result.error = "board did not answer a version query before the transfer";
    return result;
  }
  if (imageBoardType != ppuc::v2::kBoardTypeUnknown &&
      current.boardType != imageBoardType) {
    result.status = ppuc::v2::kUpdateUnsupported;
    result.error = "image is for a different board type";
    return result;
  }

  // The runtime loop must not be sending output frames into the middle of a
  // transfer. Callers stop updates first; this is the check that says so.
  if (m_runtimeEnabled) {
    result.error = "runtime updates are still running";
    return result;
  }

  const uint16_t imageCrc = ppuc::v2::Crc16Ccitt(image, imageBytes);

  uint8_t status = 0;
  uint32_t offset = 0;
  bool begun = false;
  // Retried like the chunks and the version query. A lost UpdateBegin ack used
  // to end the whole update before a byte of the image was sent, which is a
  // harsh outcome for one dropped frame when re-asking costs nothing: a board
  // that already staged treats a fresh Begin as a restart.
  for (uint8_t attempt = 0;
       attempt < RS485_COMM_VERSION_QUERY_ATTEMPTS && !begun; ++attempt) {
    sp_flush(m_pSerialPort, SP_BUF_INPUT);

    uint8_t begin[ppuc::v2::kUpdateBeginFrameBytes];
    ppuc::v2::BuildUpdateBeginFrame(begin, board, m_sequence++, m_epoch,
                                    static_cast<uint32_t>(imageBytes), imageCrc);
    if (!WriteBytes("UpdateBegin", begin, sizeof(begin))) {
      result.error = "could not send UpdateBegin";
      return result;
    }
  // Generous on purpose. A board that has never staged an update formats its
  // LittleFS partition inside this call, which erases the whole filesystem
  // region with interrupts off and the UART unserviced - far longer than a
  // frame exchange. Two seconds covered the steady-state case and nothing else,
  // so the very first update of a board always failed before sending a byte.
    begun = AwaitAdminReply(board, ppuc::v2::kAdminUpdateBeginAck, &status,
                            &offset, RS485_COMM_UPDATE_BEGIN_TIMEOUT_MS);
  }
  if (!begun) {
    result.error = "board did not acknowledge UpdateBegin";
    return result;
  }
  if (status != ppuc::v2::kUpdateOk) {
    result.status = status;
    result.error = "board refused the update";
    return result;
  }

  std::vector<uint8_t> chunk(ppuc::v2::kUpdateChunkMaxFrameBytes);
  size_t sent = 0;
  while (sent < imageBytes) {
    const uint16_t length = static_cast<uint16_t>(
        std::min<size_t>(ppuc::v2::kAdminChunkBytes, imageBytes - sent));
    const size_t frameBytes = ppuc::v2::BuildUpdateChunkFrame(
        chunk.data(), board, m_sequence++, m_epoch,
        static_cast<uint32_t>(sent), image + sent, length);

    bool acked = false;
    // A retry is worth having: a chunk lost to a transient is otherwise a
    // failed update, and the board rejects anything out of order anyway.
    for (int attempt = 0; attempt < 3 && !acked; ++attempt) {
      // Anything already buffered predates this chunk - a duplicate ack from a
      // retried UpdateBegin, or a late ack for the previous chunk - and would
      // be read in place of this chunk's answer.
      sp_flush(m_pSerialPort, SP_BUF_INPUT);
      if (!WriteBytes("UpdateChunk", chunk.data(), frameBytes)) {
        result.error = "could not send a chunk";
        result.bytesSent = sent;
        return result;
      }
      if (AwaitAdminReply(board, ppuc::v2::kAdminUpdateChunkAck, &status,
                          &offset, 1000)) {
        if (status == ppuc::v2::kUpdateOk && offset == sent) {
          acked = true;
        } else if (status != ppuc::v2::kUpdateOk) {
          result.status = status;
          result.error = "board rejected a chunk";
          result.bytesSent = sent;
          return result;
        }
      }
    }
    if (!acked) {
      result.error = "chunk was not acknowledged after 3 attempts";
      result.bytesSent = sent;
      return result;
    }

    sent += length;
    if (progress) {
      progress(board, sent, imageBytes, progressUserData);
    }
  }

  uint8_t commit[ppuc::v2::kUpdateCommitFrameBytes];
  ppuc::v2::BuildUpdateCommitFrame(commit, board, m_sequence++, m_epoch);
  if (!WriteBytes("UpdateCommit", commit, sizeof(commit))) {
    result.error = "could not send UpdateCommit";
    result.bytesSent = sent;
    return result;
  }

  // The board verifies the staged image before it writes anything, so this
  // wait covers a flash erase as well as the check.
  if (!AwaitAdminReply(board, ppuc::v2::kAdminUpdateResult, &status, &offset,
                       10000)) {
    result.error = "board did not report an update result";
    result.bytesSent = sent;
    return result;
  }

  result.status = status;
  result.bytesSent = sent;
  result.ok = (status == ppuc::v2::kUpdateOk);
  if (!result.ok) {
    result.error = "board reported the update failed";
  }
  return result;
}

bool RS485Comm::SendSwitchRefreshFrame(uint8_t nextBoard) {
  if (m_pSerialPort == NULL ||
      !ppuc::v2::IsValidRuntimeConfig(m_runtimeConfig) ||
      !ppuc::v2::IsValidBoard(nextBoard)) {
    return false;
  }

  uint8_t buffer[ppuc::v2::kSwitchRefreshFrameBytes];
  ppuc::v2::BuildBareFrame(buffer, ppuc::v2::kFrameSwitchRefresh,
                           ppuc::v2::kFlagNone, nextBoard, m_sequence++,
                           m_epoch);
  m_lastOutputSequenceSent = buffer[3];

  if (m_debug) {
    DebugPrintf("Sent V2 SwitchRefreshFrame seq=%u firstBoard=%u", buffer[3],
                nextBoard);
  }
  return WriteBytes("SwitchRefreshFrame", buffer, sizeof(buffer));
}

bool RS485Comm::SendMappingFrame(uint8_t domain, uint16_t index,
                                 uint16_t number, uint32_t spacingUs) {
  if (m_pSerialPort == NULL) {
    return false;
  }

  // Mapping bursts are large and immediately follow setup/cutover. At startup
  // they are paced like config frames so boards have time to switch from
  // fallback RX to the steady-state V2 receive path without dropping frames.
  std::this_thread::sleep_for(std::chrono::microseconds(spacingUs));

  uint8_t buffer[ppuc::v2::kMappingFrameBytes];
  ppuc::v2::BuildMappingFrame(buffer, ppuc::v2::kNoBoard, m_sequence++,
                              m_epoch, domain, index, number);

  return WriteBytes("MappingFrame", buffer, sizeof(buffer));
}

bool RS485Comm::SendMappingFrames(uint32_t spacingUs) {
  for (uint16_t i = 0; i < m_coilIndexToNumber.size(); ++i) {
    if (!SendMappingFrame(ppuc::v2::kDomainCoil, i, m_coilIndexToNumber[i],
                          spacingUs)) {
      return false;
    }
  }
  for (uint16_t i = 0; i < m_lampIndexToNumber.size(); ++i) {
    if (!SendMappingFrame(ppuc::v2::kDomainLamp, i, m_lampIndexToNumber[i],
                          spacingUs)) {
      return false;
    }
  }
  for (uint16_t i = 0; i < m_switchIndexToNumber.size(); ++i) {
    if (!SendMappingFrame(ppuc::v2::kDomainSwitch, i,
                          m_switchIndexToNumber[i], spacingUs)) {
      return false;
    }
  }
  return true;
}

bool RS485Comm::SendOutputStateFrame(uint8_t nextBoard) {
  if (m_pSerialPort == NULL ||
      !ppuc::v2::IsValidRuntimeConfig(m_runtimeConfig) ||
      !ppuc::v2::IsValidBoard(nextBoard)) {
    return false;
  }

  uint8_t coilBitmap[ppuc::v2::kMaxCoilBytes] = {0};
  uint8_t lampBitmap[ppuc::v2::kMaxLampBytes] = {0};
  uint8_t giLevels[ppuc::v2::kGiStrings] = {0};
  uint8_t holdFrames[ppuc::v2::kMaxCoilBits] = {0};
  std::lock_guard<std::mutex> lock(m_stateMutex);
  memcpy(coilBitmap, m_coilBitmap, sizeof(coilBitmap));
  memcpy(lampBitmap, m_lampBitmap, sizeof(lampBitmap));
  memcpy(giLevels, m_giLevels, sizeof(giLevels));
  memcpy(holdFrames, m_coilHoldFrames, sizeof(holdFrames));
  ApplyCoilHoldover(coilBitmap, holdFrames);
  return SendOutputStateFrameFromBuffers(nextBoard, coilBitmap, lampBitmap,
                                         giLevels);
}

bool RS485Comm::SendOutputStateFrameFromBuffers(uint8_t nextBoard,
                                                const uint8_t* coils,
                                                const uint8_t* lamps,
                                                const uint8_t* giLevels) {
  if (m_pSerialPort == NULL ||
      !ppuc::v2::IsValidRuntimeConfig(m_runtimeConfig) ||
      !ppuc::v2::IsValidBoard(nextBoard)) {
    return false;
  }

  const size_t coilBytes = ppuc::v2::BitsToBytes(m_runtimeConfig.coilBits);
  const size_t lampBytes = ppuc::v2::BitsToBytes(m_runtimeConfig.lampBits);
  const size_t payloadBytes = coilBytes + lampBytes + ppuc::v2::kGiBytes;
  const size_t frameBytes =
      ppuc::v2::kHeaderBytes + payloadBytes + ppuc::v2::kCrcBytes;
  uint8_t buffer[ppuc::v2::kHeaderBytes + ppuc::v2::kMaxCoilBytes +
                 ppuc::v2::kMaxLampBytes + ppuc::v2::kGiBytes +
                 ppuc::v2::kCrcBytes];

  ppuc::v2::BuildOutputStateFrame(buffer, nextBoard, m_sequence++, m_epoch,
                                  m_runtimeConfig, coils, lamps, giLevels);
  m_lastOutputSequenceSent = buffer[3];

  return WriteBytes("OutputStateFrame", buffer, frameBytes);
}

bool RS485Comm::IsSwitchClosed(uint16_t number) const {
  for (size_t index = 0; index < m_switchIndexToNumber.size(); ++index) {
    if (m_switchIndexToNumber[index] == number) {
      return ppuc::v2::GetBitmapBit(m_switchBitmap,
                                    static_cast<uint16_t>(index));
    }
  }
  return false;
}

void RS485Comm::RequestSwitchRefresh() {
  m_nextSwitchRefreshAt = std::chrono::steady_clock::now();
}

void RS485Comm::ApplySwitchBitmapDiff(uint8_t board, const uint8_t* bitmap,
                                      size_t bytes) {
  const uint8_t* ownershipMask =
      board < RS485_COMM_MAX_BOARDS ? m_switchOwnershipMaskByBoard[board]
                                    : nullptr;
  for (uint16_t n = 0; n < m_runtimeConfig.switchBits; ++n) {
    if (ownershipMask && !ppuc::v2::GetBitmapBit(ownershipMask, n)) {
      continue;
    }
    const bool oldState = ppuc::v2::GetBitmapBit(m_switchBitmap, n);
    const bool newState = ppuc::v2::GetBitmapBit(bitmap, n);
    if (oldState != newState) {
      int switchNumber = n;
      if (n < m_switchIndexToNumber.size()) {
        switchNumber = m_switchIndexToNumber[n];
      }
      NoteSwitchActivity(static_cast<uint16_t>(switchNumber));
      std::lock_guard<std::mutex> lock(m_switchesQueueMutex);
      m_switches.push(new PPUCSwitchState(switchNumber, newState ? 1 : 0));
    }
  }

  if (!ownershipMask) {
    memcpy(m_switchBitmap, bitmap, bytes);
    return;
  }

  for (size_t i = 0; i < bytes; ++i) {
    const uint8_t mask = ownershipMask[i];
    m_switchBitmap[i] = static_cast<uint8_t>((m_switchBitmap[i] & ~mask) |
                                             (bitmap[i] & mask));
  }
}

void RS485Comm::NoteSwitchActivity(uint16_t switchNumber) {
  if (m_switchRefreshIdleMs == 0 ||
      m_buttonSwitchNumbers.find(switchNumber) != m_buttonSwitchNumbers.end()) {
    return;
  }
  m_nextSwitchRefreshAt =
      std::chrono::steady_clock::now() +
      std::chrono::milliseconds(m_switchRefreshIdleMs);
}

bool RS485Comm::ReceiveSwitchStateFrame(uint8_t expectedBoard,
                                        uint8_t* outNextBoard,
                                        bool* outHadState,
                                        bool tokenFromPollFrame) {
  m_lastReplyWasSilent = false;
  if (m_pSerialPort == NULL ||
      !ppuc::v2::IsValidRuntimeConfig(m_runtimeConfig)) {
    return false;
  }

  const size_t switchBytes = ppuc::v2::BitsToBytes(m_runtimeConfig.switchBits);
  uint8_t header[ppuc::v2::kHeaderBytes];
  uint8_t buffer[ppuc::v2::kHeaderBytes + ppuc::v2::kSwitchStatusBytes +
                 ppuc::v2::kMaxSwitchBytes +
                 ppuc::v2::kCrcBytes];
  auto readExact = [this](uint8_t* dst, size_t bytes,
                          uint32_t timeoutMs) -> bool {
    // Match config-ack handling: libserialport may complete a blocking read
    // with only part of the requested frame on Linux, which would otherwise
    // turn a valid switch reply into a false CRC/sequence/epoch failure.
    size_t totalRead = 0;
    while (totalRead < bytes) {
      const int read =
          sp_blocking_read(m_pSerialPort, dst + totalRead, bytes - totalRead,
                           timeoutMs);
      if (read <= 0) {
        return false;
      }
      totalRead += static_cast<size_t>(read);
    }
    return true;
  };
  std::chrono::steady_clock::time_point start =
      std::chrono::steady_clock::now();
  const int64_t switchReplyWindowUs = SwitchReplyWindowUs();
  const uint32_t readTimeoutMs = SwitchReadTimeoutMs();
  auto readOneByteWithinWindow =
      [this, &start, switchReplyWindowUs](uint8_t* dst) -> bool {
    while (true) {
      const int64_t elapsedUs =
          std::chrono::duration_cast<std::chrono::microseconds>(
              std::chrono::steady_clock::now() - start)
              .count();
      if (elapsedUs >= switchReplyWindowUs) {
        return false;
      }

      const int64_t remainingUs = switchReplyWindowUs - elapsedUs;
      const uint32_t timeoutMs = static_cast<uint32_t>(
          std::max<int64_t>(1, (remainingUs + 999) / 1000));
      const int read = sp_blocking_read(m_pSerialPort, dst, 1, timeoutMs);
      if (read > 0) {
        return true;
      }
    }
  };
  bool sawAnyReplyBytes = false;
  while ((std::chrono::duration_cast<std::chrono::microseconds>(
              std::chrono::steady_clock::now() - start))
             .count() < switchReplyWindowUs) {
    if (!readOneByteWithinWindow(&header[0])) {
      break;
    }
    sawAnyReplyBytes = true;

    if (header[0] != ppuc::v2::kSyncByte) {
      continue;
    }

    if (!readExact(&header[1], ppuc::v2::kHeaderBytes - 1, readTimeoutMs)) {
      continue;
    }
    const ppuc::v2::FrameType frameType = ppuc::v2::ExtractType(header[1]);
    size_t payloadBytes = 0;
    if (frameType == ppuc::v2::kFrameSwitchState) {
      payloadBytes = ppuc::v2::SwitchPayloadBytes(m_runtimeConfig);
      if (outHadState) {
        *outHadState = true;
      }
      if (m_debug) {
        DebugPrintf("Received V2 switch state frame for board token %u",
                    expectedBoard);
      }
    } else if (frameType == ppuc::v2::kFrameSwitchNoChange) {
      payloadBytes = ppuc::v2::SwitchNoChangePayloadBytes();
      if (outHadState) {
        *outHadState = false;
      }
      if (m_debug) {
        DebugPrintf("Received V2 switch no-change frame for board token %u",
                    expectedBoard);
      }
    } else {
      if (m_debug) {
        DebugPrintf(
            "Ignoring unexpected V2 frame type 0x%02X while waiting for switch reply",
            static_cast<unsigned>(frameType));
      }
      continue;
    }

    memcpy(buffer, header, ppuc::v2::kHeaderBytes);
    if (!readExact(&buffer[ppuc::v2::kHeaderBytes],
                   payloadBytes + ppuc::v2::kCrcBytes, readTimeoutMs)) {
      continue;
    }

    // The CRC first, before a single byte of the reply is believed.
    //
    // The epoch, the status flags and the next-board token used to be acted on
    // ahead of this check. A reply damaged on the wire then had its garbage
    // taken at its word: a wrong epoch byte started a session resync, and a
    // flags byte with the needs-setup bit set was reported as "board N
    // restarted and lost its configuration", which ends the game. On Dirty
    // Harry that is how games ended - the board had not restarted, and the
    // line in the log carried the same timestamp as the CRC error.
    const size_t frameBytes =
        ppuc::v2::kHeaderBytes + payloadBytes + ppuc::v2::kCrcBytes;
    const uint16_t receivedCrc =
        (static_cast<uint16_t>(buffer[frameBytes - 2]) << 8) |
        static_cast<uint16_t>(buffer[frameBytes - 1]);
    const uint16_t calculatedCrc =
        ppuc::v2::Crc16Ccitt(buffer, frameBytes - ppuc::v2::kCrcBytes);
    if (receivedCrc != calculatedCrc) {
      ReportAnomaly(Anomaly::FrameCrc, "Invalid V2 switch frame CRC: got=%04X expected=%04X",
                  receivedCrc, calculatedCrc);
      // A reply that failed its CRC may have carried a change this host will
      // now never see, and the bitmap is stale until something says otherwise.
      // The host knows that here, so it asks rather than waiting for the
      // periodic refresh to come round: healing what is known to be lost is
      // what makes it safe to let that interval be long.
      RequestSwitchRefresh();
      return false;
    }

    const uint8_t epochSeen = buffer[ppuc::v2::kHeaderBytes];
    const uint8_t lastHostSequenceSeen = buffer[ppuc::v2::kHeaderBytes + 1];
    if (SwitchReplyIsStale(tokenFromPollFrame, lastHostSequenceSeen,
                           m_lastOutputSequenceSent)) {
      // Not this board's reply. Keep reading for the real one.
      ++m_staleSwitchReplies;
      ReportAnomaly(Anomaly::StaleSwitchReply,
                    "Dropped a stale V2 switch reply while waiting for board "
                    "%u: seen=%u sent=%u",
                    expectedBoard, lastHostSequenceSeen,
                    m_lastOutputSequenceSent);
      continue;
    }

    if (outNextBoard) {
      *outNextBoard = header[2];
    }

    const uint8_t statusFlags = buffer[ppuc::v2::kHeaderBytes + 2];
    const bool parserResynced =
        (statusFlags & ppuc::v2::kStatusParserResynced) != 0;
    const bool switchOverflow =
        (statusFlags & ppuc::v2::kStatusSwitchOverflow) != 0;

    if (epochSeen != m_epoch) {
      ReportAnomaly(Anomaly::EpochMismatch, "V2 switch reply epoch mismatch: board=%u seen=%u expected=%u",
                  expectedBoard, epochSeen, m_epoch);
    }
    // See SwitchReplyNeedsResync(): only a board in the wrong session.
    if (SwitchReplyNeedsResync(statusFlags, epochSeen, m_epoch)) {
      if (epochSeen == m_epoch) {
        ReportAnomaly(Anomaly::BoardStatus, "V2 switch reply requested resync: board=%u flags=0x%02X",
                    expectedBoard, statusFlags);
      }
      m_needSessionResync = true;
    } else if (lastHostSequenceSeen != m_lastOutputSequenceSent ||
               (statusFlags & ppuc::v2::kStatusSequenceGap) != 0) {
      // The board missed a frame, or this reply is to an older poll than the
      // last one sent. The next snapshot puts the outputs right. No switch
      // refresh either: this reply arrived, so no switch report was lost, and
      // a refresh restarts the boards' switch readers. A reply that did go
      // missing is a missed chain, which asks for one.
      ++m_framesLostTolerated;
      ReportAnomaly(Anomaly::BoardStatus,
                    "V2 board missed a frame, left to the next snapshot: "
                    "board=%u flags=0x%02X seen=%u sent=%u",
                    expectedBoard, statusFlags, lastHostSequenceSeen,
                    m_lastOutputSequenceSent);
    }
    if ((statusFlags & ppuc::v2::kStatusNeedsSetup) != 0) {
      // Counted separately from the resync above. A board only asks for setup
      // at runtime if it restarted, and a resync cannot put back the per-device
      // configuration it lost.
      m_lastBoardLostConfiguration = expectedBoard;
      ++m_boardsLostConfigurationCount;
      ReportAnomaly(Anomaly::BoardStatus,
                    "Board %u restarted and lost its configuration",
                    expectedBoard);
    }

    if (parserResynced || switchOverflow) {
      ReportAnomaly(Anomaly::BoardStatus, "V2 switch reply status flags: board=%u flags=0x%02X%s%s",
                  expectedBoard, statusFlags,
                  parserResynced ? " parser-resynced" : "",
                  switchOverflow ? " switch-overflow" : "");
    }

    if (frameType == ppuc::v2::kFrameSwitchState) {
      ApplySwitchBitmapDiff(
          expectedBoard,
          &buffer[ppuc::v2::kHeaderBytes + ppuc::v2::kSwitchStatusBytes],
          switchBytes);
      if (m_debug) {
        DebugPrintf("Applied V2 switch bitmap diff for board token %u",
                    expectedBoard);
      }
    }
    return true;
  }

  ReportAnomaly(Anomaly::SwitchChainMiss,
      "Timed out waiting for V2 switch reply for board token %u (windowUs=%lld readTimeoutMs=%u sawBytes=%s inputWaiting=%d lastOutputSeq=%u epoch=%u)",
      expectedBoard, static_cast<long long>(switchReplyWindowUs),
      static_cast<unsigned>(readTimeoutMs), sawAnyReplyBytes ? "yes" : "no",
      static_cast<int>(sp_input_waiting(m_pSerialPort)),
      static_cast<unsigned>(m_lastOutputSequenceSent),
      static_cast<unsigned>(m_epoch));
  if (sp_input_waiting(m_pSerialPort) <= 0) {
    sp_flush(m_pSerialPort, SP_BUF_INPUT);
  }
  m_lastReplyWasSilent = !sawAnyReplyBytes;
  return false;
}

void RS485Comm::SetFlippersEnabled(bool enabled) {
  m_flippersEnabled = enabled ? 1 : 0;
  m_flipperEnableDue = true;
}

bool RS485Comm::SetFastFlipEnabled(uint16_t coil, bool enabled) {
  std::lock_guard<std::mutex> lock(m_fastFlipMutex);
  return m_fastFlips.Set(coil, enabled);
}

bool RS485Comm::IsFastFlipEnabled(uint16_t coil) {
  std::lock_guard<std::mutex> lock(m_fastFlipMutex);
  return m_fastFlips.IsEnabled(coil);
}

bool RS485Comm::IsInSwitchChain(uint8_t board) const {
  for (uint8_t i = 0; i < m_switchBoardCounter; ++i) {
    if (m_switchBoards[i] == board) {
      return true;
    }
  }
  return false;
}

// A virtual board in the chain answers for itself when the token reaches it.
// One outside it is sent here, between two polls: a SwitchState frame handing
// the token to no board, which every board merges like another board's reply.
void RS485Comm::SendDueOffChainVirtualSwitches() {
  std::vector<uint8_t> due;
  {
    std::lock_guard<std::mutex> lock(m_offChainVirtualMutex);
    due = m_offChainVirtual.TakeDue(std::chrono::steady_clock::now());
  }
  for (const uint8_t board : due) {
    if (IsInSwitchChain(board)) {
      continue;
    }
    SendVirtualSwitchReply(board, ppuc::v2::kNoBoard, nullptr,
                           /*forceState*/ true, /*replyDelay*/ false);
  }
}

void RS485Comm::SendDueFastFlips() {
  std::vector<std::pair<uint16_t, bool>> due;
  {
    std::lock_guard<std::mutex> lock(m_fastFlipMutex);
    due = m_fastFlips.TakeDue(std::chrono::steady_clock::now());
  }
  for (const auto& [coil, enabled] : due) {
    Event fastFlip(EVENT_SOURCE_FAST_FLIP, coil, enabled ? 1 : 0);
    SendEvent(&fastFlip);
  }
}

bool RS485Comm::SetGiProgram(const ppuc::v2::GiProgram& program) {
  if (!ppuc::v2::IsValidGiProgram(program)) {
    return false;
  }
  std::lock_guard<std::mutex> lock(m_giProgramMutex);
  if (!m_giPrograms.Set(program)) {
    return false;
  }
  m_giProgramsDue = true;
  return true;
}

// Broadcast: the host does not need to know which board carries a string, and
// one frame reaches them all. Unanswered, so no token and no reply window.
void RS485Comm::SendDueGiPrograms() {
  if (!m_giProgramsSupported.load() || m_pSerialPort == NULL) {
    return;
  }
  while (true) {
    ppuc::v2::GiProgram program;
    {
      std::lock_guard<std::mutex> lock(m_giProgramMutex);
      if (!m_giPrograms.TakeDue(program)) {
        m_giProgramsDue = false;
        return;
      }
    }
    uint8_t frame[ppuc::v2::kGiProgramFrameBytes];
    ppuc::v2::BuildGiProgramFrame(frame, ppuc::v2::kNoBoard, m_sequence++,
                                  m_epoch, program);
    if (m_debug) {
      DebugPrintf("GI program string=%u effect=%u colors=%u period=%u",
                  static_cast<unsigned>(program.string),
                  static_cast<unsigned>(program.effect),
                  static_cast<unsigned>(program.colorCount),
                  static_cast<unsigned>(program.periodMs));
    }
    if (!WriteBytes("GI program frame", frame, sizeof(frame))) {
      // Not lost: it goes out with the next pass.
      std::lock_guard<std::mutex> lock(m_giProgramMutex);
      m_giPrograms.MarkSentDue();
      return;
    }
  }
}

bool RS485Comm::SetLampColor(const ppuc::v2::LampColor& color) {
  std::lock_guard<std::mutex> lock(m_lampColorMutex);
  if (!m_lampColors.Set(color)) {
    return false;
  }
  m_lampColorsDue = true;
  return true;
}

ppuc::v2::LampColor RS485Comm::GetLampColor(uint16_t lamp) {
  std::lock_guard<std::mutex> lock(m_lampColorMutex);
  return m_lampColors.Get(lamp);
}

// Broadcast like a GI program: the host does not need to know which board
// carries a lamp's LEDs. One lamp per pass of the run loop, so a show that
// colors many inserts at once holds the next output frame back by one 15-byte
// frame at most (0.6 ms at 250000 baud), never by all of them: the switch
// poll that follows it carries the optos in front of a diverter.
void RS485Comm::SendDueLampColor() {
  if (!m_lampColorsSupported.load() || m_pSerialPort == NULL) {
    return;
  }
  ppuc::v2::LampColor color;
  {
    std::lock_guard<std::mutex> lock(m_lampColorMutex);
    if (!m_lampColors.TakeDue(color)) {
      m_lampColorsDue = false;
      return;
    }
    m_lampColorsDue = m_lampColors.AnyDue();
  }
  uint8_t frame[ppuc::v2::kLampColorFrameBytes];
  ppuc::v2::BuildLampColorFrame(frame, ppuc::v2::kNoBoard, m_sequence++,
                                m_epoch, color);
  if (m_debug) {
    if (color.configured) {
      DebugPrintf("lamp color lamp=%u configured",
                  static_cast<unsigned>(color.lamp));
    } else {
      DebugPrintf("lamp color lamp=%u rgb=%06X",
                  static_cast<unsigned>(color.lamp),
                  static_cast<unsigned>(color.rgb));
    }
  }
  if (!WriteBytes("lamp color frame", frame, sizeof(frame))) {
    // Not lost: it goes out with the next pass.
    std::lock_guard<std::mutex> lock(m_lampColorMutex);
    m_lampColors.MarkSentDue();
    m_lampColorsDue = true;
  }
}

bool RS485Comm::SendEvent(Event* event) {
  if (!event || m_pSerialPort == NULL) {
    return false;
  }

  uint8_t frame[ppuc::v2::kTriggerFrameBytes];
  ppuc::v2::BuildTriggerFrame(frame, ppuc::v2::kNoBoard, m_sequence++, m_epoch,
                              event->sourceId, event->eventId, event->value);
  return WriteBytes("trigger frame", frame, sizeof(frame));
}

Event* RS485Comm::receiveEvent() {
  if (m_pSerialPort != NULL) {
    std::chrono::steady_clock::time_point start =
        std::chrono::steady_clock::now();

    // Set a timeout of 8ms when waiting for an I/O board event.
    // The RS485 converter on the board itself requires 1ms to toggle
    // send/receive mode.
    while ((std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - start))
               .count() < 8000) {
      // printf("Available %d\n", m_serialPort.Available());
      if ((int)sp_input_waiting(m_pSerialPort) >= 6) {
        uint8_t startByte;
        sp_blocking_read(m_pSerialPort, &startByte, 1,
                         RS485_COMM_SERIAL_READ_TIMEOUT);
        if (startByte == 255) {
          uint8_t sourceId;
          sp_blocking_read(m_pSerialPort, &sourceId, 1,
                           RS485_COMM_SERIAL_READ_TIMEOUT);
          if (sourceId != 0) {
            uint8_t eventIdHigh;
            uint8_t eventIdLow;
            sp_blocking_read(m_pSerialPort, &eventIdHigh, 1,
                             RS485_COMM_SERIAL_READ_TIMEOUT);
            sp_blocking_read(m_pSerialPort, &eventIdLow, 1,
                             RS485_COMM_SERIAL_READ_TIMEOUT);
            uint16_t eventId = (((uint16_t)eventIdHigh) << 8) + eventIdLow;
            if (eventId != 0) {
              uint8_t value;
              sp_blocking_read(m_pSerialPort, &value, 1,
                               RS485_COMM_SERIAL_READ_TIMEOUT);

              uint8_t stopByte;
              sp_blocking_read(m_pSerialPort, &stopByte, 1,
                               RS485_COMM_SERIAL_READ_TIMEOUT);
              if (stopByte == 0b10101010) {
                sp_blocking_read(m_pSerialPort, &stopByte, 1,
                                 RS485_COMM_SERIAL_READ_TIMEOUT);
                if (stopByte == 0b01010101) {
                  if (m_debug) {
                    // @todo use logger
                    printf("Received Event %d %d %d\n", sourceId, eventId,
                           value);
                  }
                  return new Event(sourceId, eventId, value);
                } else if (m_debug) {
                  // @todo use logger
                  printf("Received wrong second stop byte %d\n", stopByte);
                }
              } else if (m_debug) {
                // @todo use logger
                printf("Received wrong first stop byte %d\n", stopByte);
              }
            } else if (m_debug) {
              // @todo use logger
              printf("Received illegal event id %d\n", eventId);
            }
          } else if (m_debug) {
            // @todo use logger
            printf("Received illegal source id %d\n", sourceId);
          }

          // Something went wrong after the start byte, try to get back in sync.
          while (sp_input_waiting(m_pSerialPort) > 0) {
            if (m_debug) {
              // @todo use logger
              printf("Error: Lost sync, %d bytes remaining\n",
                     sp_input_waiting(m_pSerialPort));
            }
            uint8_t stopByte;
            sp_blocking_read(m_pSerialPort, &stopByte, 1,
                             RS485_COMM_SERIAL_READ_TIMEOUT);
            if (stopByte == 0b10101010) {
              sp_blocking_read(m_pSerialPort, &stopByte, 1,
                               RS485_COMM_SERIAL_READ_TIMEOUT);
              if (stopByte == 0b01010101) {
                // Now we should be back in sync.
                break;
              }
            }
          }
        }
      }
    }
    if (m_debug) {
      // @todo use logger
      printf("Timeout when waiting for events from i/o boards\n");
    }
  } else if (m_debug) {
    // @todo use logger
    printf("RS485 Error\n");
  }

  return nullptr;
}

void RS485Comm::PollEvents(int board) {
  if (m_debug) {
    // @todo use logger
    printf("Polling board %d ...\n", board);
  }

  Event* event = new Event(EVENT_POLL_EVENTS, 1, board);
  if (SendEvent(event)) {
    delete event;
    // Wait until the i/o board switched to RS485 send mode.
    std::this_thread::sleep_for(
        std::chrono::microseconds(RS485_MODE_SWITCH_DELAY));

    bool null_event = false;
    Event* event_recv;
    while (!null_event && (event_recv = receiveEvent())) {
      switch (event_recv->sourceId) {
        case EVENT_PONG:
          if ((int)event_recv->value < RS485_COMM_MAX_BOARDS) {
            m_activeBoards[(int)event_recv->value] = true;
            if (m_debug) {
              // @todo user logger
              printf("Found i/o board %d\n", (int)event_recv->value);
            }
          }
          break;

        case EVENT_NULL:
          null_event = true;
          break;

        case EVENT_SOURCE_SWITCH:
          m_switchesQueueMutex.lock();
          m_switches.push(
              new PPUCSwitchState(event_recv->eventId, event_recv->value));
          m_switchesQueueMutex.unlock();
          break;

        default:
          // @todo handle events like error reports, broken coils, ...
          break;
      }

      delete event_recv;
    }

    // Wait until the i/o board switched back to RS485 receive mode.
    std::this_thread::sleep_for(
        std::chrono::microseconds(RS485_MODE_SWITCH_DELAY));
  } else {
    delete event;
  }
}

#include "BusTransport.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>

#include "libserialport.h"

#ifdef _WIN32
// The board simulator's bus is an AF_UNIX socket on Windows too (Windows 10
// 1803 and later), so sim:<path> means the same everywhere.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
// clang-format off
#include <winsock2.h>
#include <ws2tcpip.h>
#include <afunix.h>
// clang-format on
#else
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace ppuc {

namespace {

class SerialTransport : public BusTransport {
 public:
  SerialTransport(struct sp_port* port, struct sp_port_config* savedConfig)
      : m_port(port), m_savedConfig(savedConfig) {}
  ~SerialTransport() override { Close(); }

  int BlockingWrite(const void* data, size_t size,
                    unsigned int timeoutMs) override {
    return sp_blocking_write(m_port, data, size, timeoutMs);
  }
  int BlockingRead(void* data, size_t size, unsigned int timeoutMs) override {
    return sp_blocking_read(m_port, data, size, timeoutMs);
  }
  int InputWaiting() override { return sp_input_waiting(m_port); }
  void Drain() override { sp_drain(m_port); }
  void FlushInput() override { sp_flush(m_port, SP_BUF_INPUT); }
  void FlushBoth() override { sp_flush(m_port, SP_BUF_BOTH); }
  std::string LastError() override {
    char* message = sp_last_error_message();
    std::string text = message ? message : "";
    if (message) sp_free_error_message(message);
    return text;
  }

  void Close() override {
    if (!m_port) return;
    // Some USB-RS485 adapters/drivers keep modem-control/flow-control state
    // across close/open cycles. Drain and explicitly deassert those lines
    // before closing so the next run starts from a neutral adapter state.
    sp_drain(m_port);
    sp_flush(m_port, SP_BUF_INPUT);
    sp_set_flowcontrol(m_port, SP_FLOWCONTROL_NONE);
    sp_set_rts(m_port, SP_RTS_OFF);
    sp_set_dtr(m_port, SP_DTR_OFF);
    if (m_savedConfig) {
      sp_set_config(m_port, m_savedConfig);
      sp_free_config(m_savedConfig);
      m_savedConfig = nullptr;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    sp_close(m_port);
    sp_free_port(m_port);
    m_port = nullptr;
  }

 private:
  struct sp_port* m_port;
  struct sp_port_config* m_savedConfig;
};

std::unique_ptr<BusTransport> OpenSerial(const char* device, int baudRate,
                                         bool debug) {
  struct sp_port* port = nullptr;
  enum sp_return result = sp_get_port_by_name(device, &port);
  if (result != SP_OK) {
    if (debug)
      printf("sp_get_port_by_name failed for %s: %d\n", device, result);
    return nullptr;
  }
  result = sp_open(port, SP_MODE_READ_WRITE);
  if (result != SP_OK) {
    if (debug) printf("sp_open failed for %s: %d\n", device, result);
    sp_free_port(port);
    return nullptr;
  }

  struct sp_port_config* config = nullptr;
  sp_new_config(&config);
  sp_get_config(port, config);
  auto fail = [&](const char* what) -> std::unique_ptr<BusTransport> {
    if (debug) printf("%s\n", what);
    sp_free_config(config);
    sp_close(port);
    sp_free_port(port);
    return nullptr;
  };
  if (sp_set_config_baudrate(config, baudRate) != SP_OK)
    return fail("sp_set_baudrate failed");
  if (sp_set_config_bits(config, 8) != SP_OK ||
      sp_set_config_parity(config, SP_PARITY_NONE) != SP_OK ||
      sp_set_config_stopbits(config, 1) != SP_OK ||
      sp_set_config_xon_xoff(config, SP_XONXOFF_DISABLED) != SP_OK ||
      sp_set_config_flowcontrol(config, SP_FLOWCONTROL_NONE) != SP_OK) {
    return fail("sp_set_* serial config failed");
  }
  if (sp_set_config(port, config) != SP_OK) return fail("sp_set_config failed");
  // Apply a fully passive host-side serial state. This avoids adapters getting
  // wedged by inherited flow-control or modem-control settings between runs.
  sp_set_flowcontrol(port, SP_FLOWCONTROL_NONE);
  sp_set_rts(port, SP_RTS_OFF);
  sp_set_dtr(port, SP_DTR_OFF);
  return std::unique_ptr<BusTransport>(new SerialTransport(port, config));
}

// The socket calls the simulator's bus needs, for POSIX and Winsock.
#ifdef _WIN32
using SocketHandle = SOCKET;
const SocketHandle kNoSocket = INVALID_SOCKET;
inline void CloseSocket(SocketHandle s) { closesocket(s); }
inline bool SocketInterrupted() { return WSAGetLastError() == WSAEINTR; }
inline bool SocketWouldBlock() { return WSAGetLastError() == WSAEWOULDBLOCK; }
inline std::string SocketError() {
  return "socket error " + std::to_string(WSAGetLastError());
}
inline int PollSocket(SocketHandle s, short events, int ms) {
  WSAPOLLFD pfd = {s, events, 0};
  return WSAPoll(&pfd, 1, ms);
}
inline int SocketBytesWaiting(SocketHandle s) {
  u_long bytes = 0;
  if (ioctlsocket(s, FIONREAD, &bytes) != 0) return -1;
  return (int)bytes;
}
inline void SetSocketNonBlocking(SocketHandle s) {
  u_long on = 1;
  ioctlsocket(s, FIONBIO, &on);
}
// Winsock is started once per process; later calls only count.
inline bool StartSockets() {
  static const bool started = [] {
    WSADATA data;
    return WSAStartup(MAKEWORD(2, 2), &data) == 0;
  }();
  return started;
}
#else
using SocketHandle = int;
const SocketHandle kNoSocket = -1;
inline void CloseSocket(SocketHandle s) { close(s); }
inline bool SocketInterrupted() { return errno == EINTR; }
inline bool SocketWouldBlock() {
  return errno == EAGAIN || errno == EWOULDBLOCK;
}
inline std::string SocketError() { return strerror(errno); }
inline int PollSocket(SocketHandle s, short events, int ms) {
  pollfd pfd = {s, events, 0};
  return poll(&pfd, 1, ms);
}
inline int SocketBytesWaiting(SocketHandle s) {
  int bytes = 0;
  if (ioctl(s, FIONREAD, &bytes) != 0) return -1;
  return bytes;
}
inline void SetSocketNonBlocking(SocketHandle s) {
  fcntl(s, F_SETFL, fcntl(s, F_GETFL) | O_NONBLOCK);
}
inline bool StartSockets() { return true; }
#endif

// The board simulator's bus socket. It paces the bytes at the wire's baud
// rate itself, so this only moves them.
class SocketTransport : public BusTransport {
 public:
  explicit SocketTransport(SocketHandle fd) : m_fd(fd) {}
  ~SocketTransport() override { Close(); }

  int BlockingWrite(const void* data, size_t size,
                    unsigned int timeoutMs) override {
    const char* p = static_cast<const char*>(data);
    size_t done = 0;
    const auto deadline = Deadline(timeoutMs);
    while (done < size) {
      const long n = (long)send(m_fd, p + done, (int)(size - done), kSendFlags);
      if (n > 0) {
        done += (size_t)n;
        continue;
      }
      if (n < 0 && SocketInterrupted()) continue;
      if (n < 0 && SocketWouldBlock()) {
        if (!WaitFor(POLLOUT, deadline, timeoutMs)) break;
        continue;
      }
      m_error = n == 0 ? "simulator closed the bus" : SocketError();
      return done > 0 ? (int)done : -1;
    }
    return (int)done;
  }

  int BlockingRead(void* data, size_t size, unsigned int timeoutMs) override {
    char* p = static_cast<char*>(data);
    size_t done = 0;
    const auto deadline = Deadline(timeoutMs);
    while (done < size) {
      const long n = (long)recv(m_fd, p + done, (int)(size - done), 0);
      if (n > 0) {
        done += (size_t)n;
        continue;
      }
      if (n < 0 && SocketInterrupted()) continue;
      if (n < 0 && SocketWouldBlock()) {
        if (!WaitFor(POLLIN, deadline, timeoutMs)) break;
        continue;
      }
      m_error = n == 0 ? "simulator closed the bus" : SocketError();
      return done > 0 ? (int)done : -1;
    }
    return (int)done;
  }

  int InputWaiting() override { return SocketBytesWaiting(m_fd); }

  void Drain() override {}

  void FlushInput() override {
    char scratch[512];
    while (recv(m_fd, scratch, sizeof(scratch), 0) > 0) {
    }
  }

  void FlushBoth() override { FlushInput(); }
  std::string LastError() override { return m_error; }

  void Close() override {
    if (m_fd != kNoSocket) CloseSocket(m_fd);
    m_fd = kNoSocket;
  }

 private:
#ifdef MSG_NOSIGNAL
  static constexpr int kSendFlags = MSG_NOSIGNAL;
#else
  static constexpr int kSendFlags = 0;
#endif

  static std::chrono::steady_clock::time_point Deadline(
      unsigned int timeoutMs) {
    return std::chrono::steady_clock::now() +
           std::chrono::milliseconds(timeoutMs);
  }

  bool WaitFor(short events, std::chrono::steady_clock::time_point deadline,
               unsigned int timeoutMs) {
    int waitMs = -1;
    if (timeoutMs != 0) {
      const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                            deadline - std::chrono::steady_clock::now())
                            .count();
      if (left <= 0) return false;
      waitMs = (int)left;
    }
    return PollSocket(m_fd, events, waitMs) > 0;
  }

  SocketHandle m_fd;
  std::string m_error;
};

std::unique_ptr<BusTransport> OpenSocket(const char* path, bool debug) {
  if (!StartSockets()) {
    if (debug) printf("Cannot start Winsock for the board simulator\n");
    return nullptr;
  }
  const SocketHandle fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd == kNoSocket) return nullptr;
  sockaddr_un addr = {};
  addr.sun_family = AF_UNIX;
  if (strlen(path) >= sizeof(addr.sun_path)) {
    if (debug) printf("Simulator socket path too long: %s\n", path);
    CloseSocket(fd);
    return nullptr;
  }
  strncpy(addr.sun_path, path, sizeof(addr.sun_path) - 1);
  if (connect(fd, (sockaddr*)&addr, sizeof(addr)) != 0) {
    if (debug)
      printf("Cannot reach the board simulator at %s: %s\n", path,
             SocketError().c_str());
    CloseSocket(fd);
    return nullptr;
  }
#ifdef SO_NOSIGPIPE
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
  SetSocketNonBlocking(fd);
  return std::unique_ptr<BusTransport>(new SocketTransport(fd));
}

}  // namespace

bool IsSimulatorPort(const char* device) {
  return device && strncmp(device, kSimulatorPortPrefix,
                           strlen(kSimulatorPortPrefix)) == 0;
}

std::unique_ptr<BusTransport> OpenBusTransport(const char* device, int baudRate,
                                               bool debug) {
  if (IsSimulatorPort(device)) {
    return OpenSocket(device + strlen(kSimulatorPortPrefix), debug);
  }
  return OpenSerial(device, baudRate, debug);
}

}  // namespace ppuc

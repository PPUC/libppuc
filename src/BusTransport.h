#pragma once

// The RS485 bus as RS485Comm uses it: open, blocking read and write with a
// timeout, bytes waiting, drain and flush.
//
// SerialTransport is the USB-RS485 adapter or the Raspberry Pi UART through
// libserialport, as before. SocketTransport connects to io-boards' board
// simulator (io-boards docs/SIMULATOR.md), selected by a serial port named
// sim:<path of its bus socket>. A pseudo-terminal would have needed no
// second transport, but libserialport cannot open one: the 250000 baud of
// ppuc::v2::kBaudRate needs IOSSIOSPEED on macOS, and sp_open() reads the
// modem lines with TIOCMGET, both of which a pty refuses.

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace ppuc {

class BusTransport {
 public:
  virtual ~BusTransport() = default;
  // Bytes written, or a negative value on error.
  virtual int BlockingWrite(const void* data, size_t size,
                            unsigned int timeoutMs) = 0;
  // Bytes read, at most `size`, waiting up to `timeoutMs` (0: forever) for
  // all of them; fewer on timeout. Negative on error.
  virtual int BlockingRead(void* data, size_t size, unsigned int timeoutMs) = 0;
  virtual int InputWaiting() = 0;
  virtual void Drain() = 0;
  virtual void FlushInput() = 0;
  virtual void FlushBoth() = 0;
  virtual std::string LastError() = 0;
  // Leaves the line as a next run should find it, then closes it.
  virtual void Close() = 0;
};

// The prefix of a serial port name that selects the board simulator.
constexpr const char* kSimulatorPortPrefix = "sim:";

bool IsSimulatorPort(const char* device);

// Opens the bus at `device` with the protocol's 8N1 at `baudRate`; nullptr
// when it cannot be opened. `debug` prints why.
std::unique_ptr<BusTransport> OpenBusTransport(const char* device, int baudRate,
                                               bool debug);

}  // namespace ppuc

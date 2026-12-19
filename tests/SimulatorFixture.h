#pragma once

// Runs io-boards' board simulator (io-boards docs/SIMULATOR.md) for a test:
// the real firmware of the pinned io-boards, one process per board, with
// libppuc talking to it through a serial port named sim:<socket>.
//
// The simulator is found through PPUC_IO_SIM, the folder holding ppuc-io-sim
// and its ppuc-io-sim-board-* programs (io-boards sim/build.sh). Without it
// the tests that need it skip themselves.

#ifndef _WIN32

#include <signal.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "doctest.h"

namespace ppuc_test {

inline std::string SimulatorDir() {
  const char* dir = std::getenv("PPUC_IO_SIM");
  return dir ? dir : "";
}

// The value of "key" in one flat line of the state API, as text.
inline std::string SimValue(const std::string& line, const char* key) {
  const std::string needle = std::string("\"") + key + "\":";
  size_t at = line.find(needle);
  if (at == std::string::npos) return "";
  at += needle.size();
  if (at < line.size() && line[at] == '"') {
    const size_t end = line.find('"', at + 1);
    return line.substr(at + 1, end - at - 1);
  }
  size_t end = at;
  while (end < line.size() && line[end] != ',' && line[end] != '}') end++;
  return line.substr(at, end - at);
}

class Simulator {
 public:
  // `boardsYaml`: the io-boards.yaml whose boards: section the simulator
  // starts.
  Simulator(const std::string& boardsYaml, const std::string& extraArgs = "") {
    static int counter = 0;
    m_socket = std::string("/tmp/ppuc-sim-test-") + std::to_string(getpid()) +
               "-" + std::to_string(counter++) + ".sock";
    int out[2];
    REQUIRE(pipe(out) == 0);
    const std::string binary = SimulatorDir() + "/ppuc-io-sim";
    m_pid = fork();
    REQUIRE(m_pid >= 0);
    if (m_pid == 0) {
      dup2(out[1], STDOUT_FILENO);
      close(out[0]);
      close(out[1]);
      std::vector<std::string> args = {binary, "--config", boardsYaml,
                                       "--socket", m_socket};
      size_t start = 0;
      while (start < extraArgs.size()) {
        size_t end = extraArgs.find(' ', start);
        if (end == std::string::npos) end = extraArgs.size();
        if (end > start) args.push_back(extraArgs.substr(start, end - start));
        start = end + 1;
      }
      std::vector<char*> argv;
      for (auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
      argv.push_back(nullptr);
      execv(binary.c_str(), argv.data());
      _exit(127);
    }
    close(out[1]);
    // Wait for READY.
    std::string text;
    char c;
    while (text.find("READY") == std::string::npos && read(out[0], &c, 1) == 1)
      text += c;
    close(out[0]);
    REQUIRE_MESSAGE(text.find("READY") != std::string::npos,
                    "ppuc-io-sim did not start: " << text);

    m_stateFd = socket(AF_UNIX, SOCK_STREAM, 0);
    sockaddr_un addr = {};
    addr.sun_family = AF_UNIX;
    const std::string statePath = m_socket + ".state";
    strncpy(addr.sun_path, statePath.c_str(), sizeof(addr.sun_path) - 1);
    REQUIRE(connect(m_stateFd, (sockaddr*)&addr, sizeof(addr)) == 0);
    Send("{\"cmd\":\"subscribe\"}");
    m_reader = std::thread([this] { Read(); });
  }

  ~Simulator() {
    Send("{\"cmd\":\"quit\"}");
    shutdown(m_stateFd, SHUT_RDWR);
    if (m_reader.joinable()) m_reader.join();
    close(m_stateFd);
    if (m_pid > 0) {
      for (int i = 0; i < 50 && waitpid(m_pid, nullptr, WNOHANG) == 0; i++)
        usleep(20000);
      kill(m_pid, SIGKILL);
      waitpid(m_pid, nullptr, 0);
    }
    unlink(m_socket.c_str());
  }

  std::string Port() const { return "sim:" + m_socket; }

  void Send(const std::string& line) {
    const std::string out = line + "\n";
    (void)!write(m_stateFd, out.data(), out.size());
  }

  void Switch(int number, bool closed) {
    Send("{\"cmd\":\"switch\",\"number\":" + std::to_string(number) +
         ",\"closed\":" + (closed ? "true" : "false") + "}");
  }

  void PulseSwitch(int number, int ms) {
    Send("{\"cmd\":\"switch\",\"number\":" + std::to_string(number) +
         ",\"pulseMs\":" + std::to_string(ms) + "}");
  }

  // Waits for an event line the predicate accepts, among those that arrived
  // since `from` (an index into Lines()). Returns it, or "" on timeout.
  std::string WaitFor(const std::function<bool(const std::string&)>& accept,
                      int timeoutMs, size_t from = 0) {
    std::unique_lock<std::mutex> lock(m_mutex);
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    size_t next = from;
    for (;;) {
      for (; next < m_lines.size(); next++) {
        if (accept(m_lines[next])) return m_lines[next];
      }
      if (m_cv.wait_until(lock, deadline) == std::cv_status::timeout) {
        for (; next < m_lines.size(); next++)
          if (accept(m_lines[next])) return m_lines[next];
        return "";
      }
    }
  }

  size_t Mark() {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_lines.size();
  }

  std::vector<std::string> Lines() {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_lines;
  }

 private:
  void Read() {
    std::string pending;
    char buffer[8192];
    for (;;) {
      const ssize_t n = read(m_stateFd, buffer, sizeof(buffer));
      if (n <= 0) return;
      pending.append(buffer, (size_t)n);
      size_t eol;
      std::lock_guard<std::mutex> lock(m_mutex);
      while ((eol = pending.find('\n')) != std::string::npos) {
        m_lines.push_back(pending.substr(0, eol));
        pending.erase(0, eol + 1);
      }
      m_cv.notify_all();
    }
  }

  std::string m_socket;
  pid_t m_pid = -1;
  int m_stateFd = -1;
  std::thread m_reader;
  std::mutex m_mutex;
  std::condition_variable m_cv;
  std::vector<std::string> m_lines;
};

}  // namespace ppuc_test

#endif

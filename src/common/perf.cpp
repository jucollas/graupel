#include "common/perf.h"

#include <linux/perf_event.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <fstream>
#include <thread>

#ifndef GRAUPEL_COMPILER
#define GRAUPEL_COMPILER "unknown"
#endif
#ifndef GRAUPEL_FLAGS
#define GRAUPEL_FLAGS "unknown"
#endif
#ifndef GRAUPEL_BUILD_TYPE
#define GRAUPEL_BUILD_TYPE "unknown"
#endif

namespace graupel {

CounterSample& CounterSample::operator+=(const CounterSample& o) {
  cycles += o.cycles;
  instructions += o.instructions;
  branch_misses += o.branch_misses;
  l1d_misses += o.l1d_misses;
  llc_misses += o.llc_misses;
  return *this;
}

CounterSample CounterSample::operator-(const CounterSample& o) const {
  CounterSample r;
  r.cycles = cycles - o.cycles;
  r.instructions = instructions - o.instructions;
  r.branch_misses = branch_misses - o.branch_misses;
  r.l1d_misses = l1d_misses - o.l1d_misses;
  r.llc_misses = llc_misses - o.llc_misses;
  return r;
}

PerfCounters::~PerfCounters() {
  for (int fd : fds_) {
    if (fd >= 0) ::close(fd);
  }
}

bool PerfCounters::open(std::string* error) {
  struct EventSpec {
    uint32_t type;
    uint64_t config;
  };
  const EventSpec specs[kEvents] = {
      {PERF_TYPE_HARDWARE, PERF_COUNT_HW_CPU_CYCLES},
      {PERF_TYPE_HARDWARE, PERF_COUNT_HW_INSTRUCTIONS},
      {PERF_TYPE_HARDWARE, PERF_COUNT_HW_BRANCH_MISSES},
      {PERF_TYPE_HW_CACHE, PERF_COUNT_HW_CACHE_L1D | (PERF_COUNT_HW_CACHE_OP_READ << 8) |
                               (PERF_COUNT_HW_CACHE_RESULT_MISS << 16)},
      {PERF_TYPE_HARDWARE, PERF_COUNT_HW_CACHE_MISSES},
  };
  for (int k = 0; k < kEvents; ++k) {
    perf_event_attr attr;
    std::memset(&attr, 0, sizeof attr);
    attr.size = sizeof attr;
    attr.type = specs[k].type;
    attr.config = specs[k].config;
    attr.exclude_kernel = 1;
    attr.exclude_hv = 1;
    attr.read_format = PERF_FORMAT_TOTAL_TIME_ENABLED | PERF_FORMAT_TOTAL_TIME_RUNNING;
    const long fd = ::syscall(SYS_perf_event_open, &attr, 0, -1, -1, PERF_FLAG_FD_CLOEXEC);
    if (fd < 0) {
      if (error) *error = std::string("perf_event_open failed: ") + std::strerror(errno);
      for (int j = 0; j < k; ++j) {
        ::close(fds_[j]);
        fds_[j] = -1;
      }
      return false;
    }
    fds_[k] = static_cast<int>(fd);
  }
  open_ = true;
  return true;
}

CounterSample PerfCounters::read() const {
  uint64_t values[kEvents] = {0, 0, 0, 0, 0};
  for (int k = 0; k < kEvents; ++k) {
    uint64_t buf[3] = {0, 0, 0};  // value, time enabled, time running
    if (fds_[k] < 0 || ::read(fds_[k], buf, sizeof buf) != static_cast<ssize_t>(sizeof buf)) continue;
    // Scale if the kernel had to multiplex counters.
    if (buf[2] != 0 && buf[2] < buf[1]) {
      values[k] = static_cast<uint64_t>(static_cast<double>(buf[0]) * static_cast<double>(buf[1]) /
                                        static_cast<double>(buf[2]));
    } else {
      values[k] = buf[0];
    }
  }
  CounterSample s;
  s.cycles = values[0];
  s.instructions = values[1];
  s.branch_misses = values[2];
  s.l1d_misses = values[3];
  s.llc_misses = values[4];
  return s;
}

SystemInfo system_info() {
  SystemInfo info;
  std::ifstream cpuinfo("/proc/cpuinfo");
  for (std::string line; std::getline(cpuinfo, line);) {
    if (line.starts_with("model name")) {
      const size_t colon = line.find(':');
      if (colon != std::string::npos) info.cpu_model = line.substr(colon + 2);
      break;
    }
  }
  info.logical_cpus = static_cast<int>(std::thread::hardware_concurrency());
  std::ifstream meminfo("/proc/meminfo");
  for (std::string key; meminfo >> key;) {
    if (key == "MemTotal:") {
      uint64_t kb = 0;
      meminfo >> kb;
      info.mem_total_mb = kb / 1024;
      break;
    }
    std::string rest;
    std::getline(meminfo, rest);
  }
  utsname u;
  if (::uname(&u) == 0) info.kernel = std::string(u.sysname) + " " + u.release;
  info.compiler = GRAUPEL_COMPILER;
  info.flags = GRAUPEL_FLAGS;
  info.build_type = GRAUPEL_BUILD_TYPE;
  return info;
}

}  // namespace graupel

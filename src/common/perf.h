// Hardware performance counters (via perf_event_open, no `perf` binary
// needed) and a description of the machine and build, stored with every
// benchmark result.
#pragma once

#include <cstdint>
#include <string>

namespace graupel {

struct CounterSample {
  uint64_t cycles = 0;
  uint64_t instructions = 0;
  uint64_t branch_misses = 0;
  uint64_t l1d_misses = 0;
  uint64_t llc_misses = 0;  // the kernel's generic "cache-misses" event

  CounterSample& operator+=(const CounterSample& o);
  CounterSample operator-(const CounterSample& o) const;
};

// Counts user-space events of the thread that called open(). The file
// descriptors can be read from any thread.
class PerfCounters {
 public:
  PerfCounters() = default;
  ~PerfCounters();
  PerfCounters(const PerfCounters&) = delete;
  PerfCounters& operator=(const PerfCounters&) = delete;

  // Returns false (and sets *error) if counters are not available, for example
  // when /proc/sys/kernel/perf_event_paranoid is 3 or higher.
  bool open(std::string* error);
  bool is_open() const { return open_; }
  CounterSample read() const;

 private:
  static constexpr int kEvents = 5;
  int fds_[kEvents] = {-1, -1, -1, -1, -1};
  bool open_ = false;
};

struct SystemInfo {
  std::string cpu_model;
  int logical_cpus = 0;
  uint64_t mem_total_mb = 0;
  std::string kernel;
  std::string compiler;
  std::string flags;
  std::string build_type;
};

SystemInfo system_info();

}  // namespace graupel

// A fixed-size thread pool with a single operation: run the same task on N
// workers and wait for all of them. Pipelines use it to start their workers;
// work distribution (morsels) is done by the caller with an atomic counter.
#pragma once

#include <condition_variable>
#include <cstdint>
#include <exception>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace graupel {

class ThreadPool {
 public:
  // `num_threads` counts the calling thread, which acts as worker 0. A pool of
  // size 1 starts no threads.
  explicit ThreadPool(int num_threads);
  ~ThreadPool();
  ThreadPool(const ThreadPool&) = delete;
  ThreadPool& operator=(const ThreadPool&) = delete;

  int size() const { return size_; }

  // Runs task(0..n-1) concurrently, task(0) on the calling thread, and returns
  // when all calls have finished. If any call throws, the first exception is
  // rethrown here after every worker has finished.
  void run(int n, const std::function<void(int)>& task);

 private:
  void worker_loop(int id);

  int size_;
  std::vector<std::thread> threads_;
  std::mutex mu_;
  std::condition_variable start_cv_;
  std::condition_variable done_cv_;
  const std::function<void(int)>* task_ = nullptr;
  int active_ = 0;
  int pending_ = 0;
  uint64_t generation_ = 0;
  bool stop_ = false;
  std::exception_ptr error_;
};

}  // namespace graupel

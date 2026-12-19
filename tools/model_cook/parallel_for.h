// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef MERCURY_MODEL_COOK_PARALLEL_FOR_H
#define MERCURY_MODEL_COOK_PARALLEL_FOR_H

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <exception>
#include <mutex>
#include <thread>
#include <vector>

namespace Mercury::ModelCook {

inline size_t WorkerThreadCount() {
  constexpr size_t kMaxWorkers = 32;
  return std::min(kMaxWorkers,
                  std::max<size_t>(1, std::thread::hardware_concurrency()));
}

template <typename Fn>
void ParallelFor(size_t count, Fn&& fn, size_t max_threads = 0) {
  const size_t limit = max_threads ? max_threads : WorkerThreadCount();
  const size_t threads = std::min(count, limit);
  if (threads <= 1) {
    for (size_t i = 0; i < count; i++) fn(i);
    return;
  }

  std::atomic<size_t> next{0};
  std::exception_ptr failure;
  std::mutex failure_mutex;
  auto work = [&] {
    for (size_t i = next++; i < count; i = next++) {
      try {
        fn(i);
      } catch (...) {
        std::lock_guard lock(failure_mutex);
        if (!failure) failure = std::current_exception();
        next = count;
        return;
      }
    }
  };

  std::vector<std::thread> helpers;
  try {
    helpers.reserve(threads - 1);
    for (size_t i = 1; i < threads; i++) helpers.emplace_back(work);
  } catch (...) {
    // Out of threads: finish remaining items on the calling thread.
  }
  work();
  for (auto& helper : helpers) helper.join();
  if (failure) std::rethrow_exception(failure);
}

}  // namespace Mercury::ModelCook

#endif  // MERCURY_MODEL_COOK_PARALLEL_FOR_H

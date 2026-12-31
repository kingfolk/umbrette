#include "umb/worker_pool.h"

#if defined(__APPLE__)
#include <pthread.h>
#endif

namespace umb {

WorkerPool::WorkerPool(unsigned size) {
#if defined(__APPLE__)
  const qos_class_t priority = qos_class_self(); // decides between performance and efficiency cores
#endif
  for (unsigned worker = 1; worker < size; ++worker)
    threads_.emplace_back([=, this] {
#if defined(__APPLE__)
      pthread_set_qos_class_self_np(priority, 0);
#endif
      help(worker);
    });
}

WorkerPool::~WorkerPool() {
  stop_.store(true, std::memory_order_relaxed);
  gate_.fetch_add(kLoop, std::memory_order_release);
  gate_.notify_all();
  for (std::thread& t : threads_) t.join();
}

WorkerPool& WorkerPool::serial() {
  static WorkerPool alone(1);
  return alone;
}

void WorkerPool::run(const Loop& loop) {
  loop_ = loop;
  next_.store(0, std::memory_order_relaxed);
  gate_.store((gate_.load(std::memory_order_relaxed) / kLoop + 1) * kLoop | kOpen, std::memory_order_release);
  gate_.notify_all();
  work(0);
  gate_.fetch_and(~kOpen, std::memory_order_relaxed);
  while (gate_.load(std::memory_order_acquire) % kLoop) std::this_thread::yield(); // at most one block each
}

void WorkerPool::help(unsigned worker) {
  uint64_t seen = 0; // number of the last loop that this worker joined or missed
  while (true) {
    uint64_t gate = gate_.load(std::memory_order_acquire);
    if (stop_.load(std::memory_order_relaxed)) return;
    if (gate / kLoop == seen) {
      gate_.wait(gate, std::memory_order_acquire); // polls for some microseconds before it sleeps
    } else if (!(gate & kOpen)) {
      seen = gate / kLoop;
    } else if (gate_.compare_exchange_weak(gate, gate + kHelper, std::memory_order_acquire)) {
      seen = gate / kLoop;
      work(worker);
      gate_.fetch_sub(kHelper, std::memory_order_release);
    }
  }
}

void WorkerPool::work(unsigned worker) {
  const auto [body, context, items, grain] = loop_;
  uint64_t begin = next_.load(std::memory_order_relaxed);
  while (begin < items) {
    const uint64_t size = std::max<uint64_t>((items - begin) / (4 * this->size()) / grain, 1) * grain;
    if (!next_.compare_exchange_weak(begin, begin + size, std::memory_order_relaxed)) continue;
    body(context, worker, begin, std::min(begin + size, items));
    begin = next_.load(std::memory_order_relaxed);
  }
}

} // namespace umb

#pragma once
// Threads that share the work of a loop.
//
// A loop is open to whoever comes. The caller starts on it at once, idle workers join when they notice
// it, and the caller waits only for those that joined: a worker that wakes up too late costs nothing.
// Loops of a query can take less time than waking a thread, so this matters.
//
// Blocks are large at first and shrink with the remaining work. Fast and slow cores therefore finish at
// about the same time, and yet there are few blocks to hand out.
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <memory>
#include <thread>
#include <type_traits>
#include <vector>

namespace umb {

inline constexpr size_t kCacheLine = 128; // on Apple Silicon

class WorkerPool {
public:
  /// `size` counts the thread that calls parallelFor. The others get the priority of the current thread.
  explicit WorkerPool(unsigned size = std::max(1u, std::thread::hardware_concurrency()));
  ~WorkerPool();
  WorkerPool(const WorkerPool&) = delete;

  /// A pool without threads, for work that need not be parallel.
  static WorkerPool& serial();

  unsigned size() const { return static_cast<unsigned>(threads_.size()) + 1; }

  /// Calls body(worker, begin, end) for blocks that cover [0, items). Blocks start at multiples of `grain`
  /// and run in parallel, except that those with the same worker, a number below size(), run one after the
  /// other. `body` must not throw. If the pool is busy with another loop, the caller works alone.
  template <class F>
  void parallelFor(uint64_t items, uint64_t grain, const F& body) {
    if (items == 0) return;
    if (threads_.empty() || items <= grain || busy_.exchange(true, std::memory_order_acquire)) {
      body(0u, uint64_t{0}, items);
      return;
    }
    run({[](const void* f, unsigned worker, uint64_t begin, uint64_t end) noexcept {
           (*static_cast<const F*>(f))(worker, begin, end);
         }, std::addressof(body), items, grain});
    busy_.store(false, std::memory_order_release);
  }

private:
  struct Loop {
    void (*body)(const void* context, unsigned worker, uint64_t begin, uint64_t end) noexcept = nullptr;
    const void* context = nullptr;
    uint64_t items = 0, grain = 1;
  };
  void run(const Loop& loop);
  void help(unsigned worker);
  void work(unsigned worker);

  // gate_ holds the number of the current loop, how many helpers are in it, and whether it is open.
  static constexpr uint64_t kOpen = 1, kHelper = 2, kLoop = uint64_t{1} << 32;
  Loop loop_;
  alignas(kCacheLine) std::atomic<uint64_t> gate_ = 0;
  alignas(kCacheLine) std::atomic<uint64_t> next_ = 0; // first item that nobody has taken
  alignas(kCacheLine) std::atomic<bool> busy_ = false;
  std::atomic<bool> stop_ = false;
  std::vector<std::thread> threads_;
};

} // namespace umb

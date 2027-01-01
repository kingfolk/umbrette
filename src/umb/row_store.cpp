#include "umb/row_store.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstring>
#include <stdexcept>

namespace umb {

namespace {
/// A directory for workers that have no groups yet.
constinit uint64_t noGroups[2] = {};
} // namespace

RowList::RowList(uint64_t rows) : size_(rows), capacity_(rows) {
  if (rows) data_ = reinterpret_cast<const std::byte**>(takeMemory(rows * sizeof(std::byte*)).data);
}
RowList::~RowList() {
  if (data_) giveMemory(data_, capacity_ * sizeof(std::byte*));
}

bool growRows(RowAccess* access) noexcept { return access->store->grow(*access); }

void RowStore::open(uint32_t rowBytes, uint32_t keys, unsigned workers) {
  if (isOpen()) throw std::logic_error("a row store can be filled only once");
  rowBytes_ = rowBytes;
  keys_ = keys;
  workers_ = std::vector<Worker>(workers);
}

RowAccess RowStore::accessOf(unsigned worker) {
  return {nullptr, nullptr, noGroups, 63, this, worker};
}

bool RowStore::grow(RowAccess& access) noexcept {
  Worker& w = workers_[access.worker];
  const size_t last = w.chunks.empty() ? 0 : w.chunks.back().bytes;
  const size_t bytes = std::max<size_t>(last ? std::min<size_t>(2 * last, std::max<size_t>(last, kLastChunk)) : kFirstChunk, rowBytes_);
  if (memoryInUse() + bytes > memoryLimit()) return false;
  if (last) {
    w.chunks.back().end = access.cursor;
    w.grouped += static_cast<uint64_t>(access.cursor - w.chunks.back().begin) / rowBytes_;
  }
  std::byte* const memory = takeMemory(bytes).data;
  w.chunks.push_back({memory, memory, bytes});
  access.cursor = memory;
  access.limit = memory + bytes / rowBytes_ * rowBytes_;
  if (!keys_) return true;

  const uint64_t expected = w.grouped + bytes / rowBytes_;
  const auto bits = std::clamp<uint32_t>(static_cast<uint32_t>(std::bit_width(expected)), kFirstSlotBits, kLastSlotBits);
  const bool full = w.grouped >= uint64_t{2} << kLastSlotBits;
  if (bits > w.slotBits) {
    if (w.directory) giveMemory(w.directory, sizeof(uint64_t) << w.slotBits);
    w.directory = reinterpret_cast<uint64_t*>(takeMemory(sizeof(uint64_t) << bits).data);
    w.slotBits = bits;
  } else if (!full) {
    return true;
  }
  std::memset(w.directory, 0, sizeof(uint64_t) << w.slotBits);
  if (full) {
    w.grouped = 0;
    w.restarted = true;
  } else {
    for (const Chunk& c : w.chunks)
      for (std::byte* row = c.begin; row != c.end; row += rowBytes_) {
        uint64_t& slot = w.directory[hashOf(row) >> (64 - bits)];
        std::memcpy(row, &slot, sizeof slot);
        slot = reinterpret_cast<uint64_t>(row);
      }
  }
  access.directory = w.directory;
  access.shift = 64 - w.slotBits;
  return true;
}

uint64_t RowStore::hashOf(const std::byte* row) const {
  uint64_t hash = 0;
  for (uint32_t i = 0; i < keys_; ++i) {
    uint64_t key;
    std::memcpy(&key, row + kGroupKeysAt + i * sizeof key, sizeof key);
    hash = (std::rotr(hash, kHashTurn) ^ key) * kHashFactor;
  }
  return hash;
}

Status RowStore::finish(std::span<const RowMerge> merges, WorkerPool& pool) {
  bool merging = false;
  unsigned active = 0;
  std::vector<const Chunk*> chunks;
  std::vector<uint64_t> firsts;
  uint64_t count = 0;
  for (Worker& w : workers_) {
    if (w.directory) giveMemory(w.directory, sizeof(uint64_t) << w.slotBits);
    w.directory = nullptr;
    if (w.chunks.empty()) continue;
    w.chunks.back().end = w.cursor;
    merging |= w.restarted || ++active > 1;
    for (const Chunk& c : w.chunks) {
      chunks.push_back(&c);
      firsts.push_back(count);
      count += static_cast<uint64_t>(c.end - c.begin) / rowBytes_;
    }
  }
  if (keys_ && merging) return mergeGroups(merges, pool);
  rows_ = RowList(count);
  pool.parallelFor(chunks.size(), count < 1 << 14 ? chunks.size() : 1, [&](unsigned, uint64_t i, uint64_t end) {
    for (; i < end; ++i) {
      const std::byte** out = rows_.data() + firsts[i];
      for (const std::byte* row = chunks[i]->begin; row != chunks[i]->end; row += rowBytes_) *out++ = row;
    }
  });
  return Status::Ok;
}

Status RowStore::mergeGroups(std::span<const RowMerge> merges, WorkerPool& pool) {
  constexpr uint32_t kPartBits = 6, kParts = 1 << kPartBits;
  const auto partOf = [](uint64_t hash) { return hash >> (64 - kPartBits); };
  std::vector<const Chunk*> chunks;
  uint64_t count = 0;
  for (const Worker& w : workers_)
    for (const Chunk& c : w.chunks) chunks.push_back(&c), count += static_cast<uint64_t>(c.end - c.begin) / rowBytes_;

  // Sorts the addresses by part: first counts, then writes each chunk's share to its place.
  std::vector<std::array<uint64_t, kParts>> places(chunks.size());
  const uint64_t grain = count < 1 << 12 ? chunks.size() : 1;
  pool.parallelFor(chunks.size(), grain, [&](unsigned, uint64_t i, uint64_t end) {
    for (; i < end; ++i) {
      places[i].fill(0);
      for (const std::byte* row = chunks[i]->begin; row != chunks[i]->end; row += rowBytes_) ++places[i][partOf(hashOf(row))];
    }
  });
  std::array<uint64_t, kParts + 1> begins{};
  uint64_t next = 0;
  for (uint32_t part = 0; part < kParts; ++part) {
    begins[part] = next;
    for (auto& place : places) next += std::exchange(place[part], next);
  }
  begins[kParts] = next;
  RowList sorted(count);
  pool.parallelFor(chunks.size(), grain, [&](unsigned, uint64_t i, uint64_t end) {
    for (; i < end; ++i)
      for (const std::byte* row = chunks[i]->begin; row != chunks[i]->end; row += rowBytes_) sorted.data()[places[i][partOf(hashOf(row))]++] = row;
  });

  // The first row of a group takes in the others and stays.
  std::array<uint64_t, kParts> sizes{};
  std::atomic<bool> fits = true;
  pool.parallelFor(kParts, count < 1 << 12 ? kParts : 1, [&](unsigned, uint64_t part, uint64_t end) {
    for (; part < end; ++part) {
      const std::byte** const rows = sorted.data() + begins[part];
      const uint64_t n = begins[part + 1] - begins[part];
      const auto bits = static_cast<uint32_t>(std::bit_width(n | 1));
      const Memory table = takeMemory(sizeof(uint64_t) << bits);
      auto* const slots = reinterpret_cast<uint64_t*>(table.data);
      if (!table.zeroed) std::memset(slots, 0, sizeof(uint64_t) << bits);
      uint64_t kept = 0;
      for (uint64_t i = 0; i < n; ++i) {
        auto* const row = const_cast<std::byte*>(rows[i]); // it belongs to this store
        uint64_t& slot = slots[hashOf(row) << kPartBits >> (64 - bits)];
        auto* found = reinterpret_cast<std::byte*>(slot);
        while (found && std::memcmp(found + kGroupKeysAt, row + kGroupKeysAt, keys_ * sizeof(uint64_t)) != 0)
          found = reinterpret_cast<std::byte*>(*reinterpret_cast<const uint64_t*>(found));
        if (!found) {
          std::memcpy(row, &slot, sizeof slot);
          slot = reinterpret_cast<uint64_t>(row);
          rows[kept++] = row;
          continue;
        }
        for (const RowMerge& m : merges)
          if (!m.kind->merge(found + m.offset, row + m.offset, {m.bytes, 0, 1})) fits.store(false, std::memory_order_relaxed);
      }
      sizes[part] = kept;
      giveMemory(slots, sizeof(uint64_t) << bits);
    }
  });
  uint64_t total = 0;
  for (uint32_t part = 0; part < kParts; ++part) {
    std::memmove(sorted.data() + total, sorted.data() + begins[part], sizes[part] * sizeof(std::byte*));
    total += sizes[part];
  }
  sorted.shrink(total);
  rows_ = std::move(sorted);
  return fits ? Status::Ok : Status::Overflow;
}

void RowStore::release() noexcept {
  for (Worker& w : workers_) {
    if (w.directory) giveMemory(w.directory, sizeof(uint64_t) << w.slotBits);
    for (const Chunk& c : w.chunks) giveMemory(c.begin, c.bytes);
  }
  workers_.clear();
  rows_ = {};
}

} // namespace umb

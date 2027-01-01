#include "umb/row_store.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstring>
#include <numeric>
#include <stdexcept>

namespace umb {

namespace {
/// A directory for workers that have no groups yet, and the same for those that divide them.
constinit uint64_t noGroups[2] = {};
constinit RowPart noParts[kRowParts] = {};
} // namespace

RowList::RowList(uint64_t rows) : size_(rows), capacity_(rows) {
  if (rows) data_ = reinterpret_cast<const std::byte**>(takeMemory(rows * sizeof(std::byte*)).data);
}
RowList::~RowList() {
  if (data_) giveMemory(data_, capacity_ * sizeof(std::byte*));
}

bool growRows(RowAccess* access) noexcept { return access->store->grow(*access); }

/// One row for each group among those with the same first bits of their hash.
template <uint32_t kKeys> // how many, or 0 if only the store knows
class RowStore::Groups {
public:
  Groups(const RowStore& store, uint64_t rows) : store_(store), bits_(static_cast<uint32_t>(std::bit_width(rows | 1))), table_(takeMemory(sizeof(uint64_t) << bits_)) {
    if (!table_.zeroed) std::memset(table_.data, 0, sizeof(uint64_t) << bits_);
  }
  Groups(const Groups&) = delete;
  ~Groups() { giveMemory(table_.data, sizeof(uint64_t) << bits_); }

  /// Merges the row into the one of its group that came first. If it is the first, it calls `place`, which returns where the
  /// row stays, and returns true.
  template <class Place>
  bool add(std::byte* row, bool& fits, Place&& place) {
    uint64_t& slot = reinterpret_cast<uint64_t*>(table_.data)[hash(row) << kRowPartBits >> (64 - bits_)];
    for (auto* found = reinterpret_cast<std::byte*>(slot); found; found = reinterpret_cast<std::byte*>(*reinterpret_cast<const uint64_t*>(found))) {
      if (!isSame(found, row)) continue;
      for (const RowMerge& m : store_.merges_) fits &= m.kind->merge(found + m.offset, row + m.offset, {m.bytes, 0, 1});
      return false;
    }
    std::byte* const to = place();
    std::memcpy(to, &slot, sizeof slot);
    slot = reinterpret_cast<uint64_t>(to);
    return true;
  }

private:
  static uint64_t word(const std::byte* row) {
    uint64_t key;
    std::memcpy(&key, row + kGroupKeysAt, sizeof key);
    return key;
  }
  uint64_t hash(const std::byte* row) const {
    if constexpr (kKeys == 1) return word(row) * kHashFactor;
    else return store_.hashOf(row);
  }
  bool isSame(const std::byte* a, const std::byte* b) const {
    if constexpr (kKeys == 1) return word(a) == word(b);
    else return std::memcmp(a + kGroupKeysAt, b + kGroupKeysAt, store_.keys_ * sizeof(uint64_t)) == 0;
  }

  const RowStore& store_;
  const uint32_t bits_;
  const Memory table_;
};
template <class F>
auto RowStore::withKeys(F&& f) const {
  return keys_ == 1 ? f.template operator()<1>() : f.template operator()<0>();
}

void RowStore::open(uint32_t rowBytes, uint32_t keys, unsigned workers, bool parted, std::span<const RowMerge> merges) {
  if (isOpen()) throw std::logic_error("a row store can be filled only once");
  rowBytes_ = rowBytes;
  keys_ = keys;
  parted_ = parted;
  merges_ = merges;
  fits_ = true;
  workers_ = std::vector<Worker>(workers);
}

RowAccess RowStore::accessOf(unsigned worker) {
  return {nullptr, nullptr, parted_ ? reinterpret_cast<uint64_t*>(noParts) : noGroups, 63, this, worker};
}

bool RowStore::grow(RowAccess& access) noexcept {
  if (parted_) return growParts(access);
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

// ---- Groups that are divided at once ------------------------------------------------------------------

uint64_t RowStore::Parts::rows(uint32_t part, uint32_t rowBytes) const {
  uint64_t bytes = 0;
  for (const Piece& p : pieces[part]) bytes += static_cast<uint64_t>(p.end - p.begin);
  return (bytes - static_cast<uint64_t>(open[part].limit - open[part].cursor)) / rowBytes;
}

/// Gives a new piece to every part that is full, because the access does not tell which one it was.
bool RowStore::growParts(RowAccess& access) {
  Worker& w = workers_[access.worker];
  if (!w.parts) {
    w.parts = std::make_unique<Parts>();
    access.directory = reinterpret_cast<uint64_t*>(w.parts->open.data());
  }
  Parts& p = *w.parts;
  if (p.bytes >= (memoryInUse() > memoryLimit() / 2 ? p.mergeAt / 2 : p.mergeAt)) mergeOwn(p);
  const size_t rows = std::max<size_t>(std::clamp(std::bit_floor(p.bytes >> 8), kFirstPiece, kLastPiece) / rowBytes_, 4), bytes = rows * rowBytes_;
  for (uint32_t part = 0; part < kRowParts; ++part) {
    if (p.open[part].cursor != p.open[part].limit) continue;
    Piece piece;
    if (!p.free.empty()) {
      piece = p.free.back();
      p.free.pop_back();
    } else {
      if (static_cast<size_t>(p.end - p.next) < bytes) {
        const size_t chunk = std::max<size_t>(w.chunks.empty() ? kRowParts * bytes : std::min<size_t>(2 * w.chunks.back().bytes, std::max<size_t>(w.chunks.back().bytes, kLastChunk)), bytes);
        if (memoryInUse() + chunk > memoryLimit()) return false;
        std::byte* const memory = takeMemory(chunk).data;
        w.chunks.push_back({memory, memory, chunk});
        p.next = memory, p.end = memory + chunk;
      }
      piece = {p.next, p.next + bytes};
      p.next += bytes;
    }
    p.bytes += static_cast<size_t>(piece.end - piece.begin);
    p.pieces[part].push_back(piece);
    p.open[part] = {piece.begin, piece.end};
  }
  return true;
}

/// Merges the rows of a worker if the first part says that it is worth it. As it waits longer and longer if not much goes
/// away, a row is moved a few times at most.
void RowStore::mergeOwn(Parts& p) {
  const uint64_t before = p.rows(0, rowBytes_);
  if (mergeOwn(p, 0) * 4 <= before * 3)
    for (uint32_t part = 1; part < kRowParts; ++part) mergeOwn(p, part);
  p.mergeAt = std::max(kMergeAt, 4 * p.bytes);
}
uint64_t RowStore::mergeOwn(Parts& p, uint32_t part) {
  std::vector<Piece>& pieces = p.pieces[part];
  if (pieces.empty()) return 0;
  return withKeys([&]<uint32_t kKeys>() {
    Groups<kKeys> groups(*this, p.rows(part, rowBytes_));
    bool fits = true;
    uint64_t kept = 0;
    size_t last = 0;
    std::byte* to = pieces[0].begin; // never ahead of the row that is read
    p.forEachRow(part, rowBytes_, [&](std::byte* row) {
      kept += groups.add(row, fits, [&] {
        if (to == pieces[last].end) to = pieces[++last].begin;
        if (to != row) std::memcpy(to, row, rowBytes_);
        return std::exchange(to, to + rowBytes_);
      });
    });
    if (!fits) fits_.store(false, std::memory_order_relaxed);
    for (; pieces.size() > last + 1; pieces.pop_back()) {
      p.bytes -= static_cast<size_t>(pieces.back().end - pieces.back().begin);
      p.free.push_back(pieces.back());
    }
    p.open[part] = {to, pieces.back().end};
    return kept;
  });
}

Status RowStore::mergeParts(WorkerPool& pool) {
  std::array<uint64_t, kRowParts + 1> begins{};
  for (const Worker& w : workers_)
    for (uint32_t part = 0; w.parts && part < kRowParts; ++part) begins[part + 1] += w.parts->rows(part, rowBytes_);
  std::partial_sum(begins.begin(), begins.end(), begins.begin());
  const uint64_t count = begins.back();
  RowList sorted(count);
  std::array<uint64_t, kRowParts> sizes{};
  pool.parallelFor(kRowParts, count < 1 << 12 ? kRowParts : 1, [&](unsigned, uint64_t part, uint64_t end) {
    withKeys([&]<uint32_t kKeys>() {
      for (; part < end; ++part) {
        if (begins[part] == begins[part + 1]) continue;
        Groups<kKeys> groups(*this, begins[part + 1] - begins[part]);
        const std::byte** const first = sorted.data() + begins[part];
        const std::byte** out = first;
        bool fits = true;
        for (const Worker& w : workers_)
          if (w.parts) w.parts->forEachRow(static_cast<uint32_t>(part), rowBytes_, [&](std::byte* row) {
            if (groups.add(row, fits, [&] { return row; })) *out++ = row;
          });
        sizes[part] = static_cast<uint64_t>(out - first);
        if (!fits) fits_.store(false, std::memory_order_relaxed);
      }
    });
  });
  return keep(std::move(sorted), begins, sizes);
}

/// The rows at the beginning of each part are the result.
Status RowStore::keep(RowList&& sorted, std::span<const uint64_t> begins, std::span<const uint64_t> sizes) {
  uint64_t total = 0;
  for (size_t part = 0; part < sizes.size(); ++part) {
    std::memmove(sorted.data() + total, sorted.data() + begins[part], sizes[part] * sizeof(std::byte*));
    total += sizes[part];
  }
  sorted.shrink(total);
  rows_ = std::move(sorted);
  return fits_ ? Status::Ok : Status::Overflow;
}

// ---- The end of the filling ------------------------------------------------------------------------------

Status RowStore::finish(WorkerPool& pool) {
  if (parted_) return mergeParts(pool);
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
  if (keys_ && merging) return mergeGroups(pool);
  rows_ = RowList(count);
  pool.parallelFor(chunks.size(), count < 1 << 14 ? chunks.size() : 1, [&](unsigned, uint64_t i, uint64_t end) {
    for (; i < end; ++i) {
      const std::byte** out = rows_.data() + firsts[i];
      for (const std::byte* row = chunks[i]->begin; row != chunks[i]->end; row += rowBytes_) *out++ = row;
    }
  });
  return Status::Ok;
}

Status RowStore::mergeGroups(WorkerPool& pool) {
  constexpr uint32_t kPartBits = kRowPartBits, kParts = kRowParts;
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
  pool.parallelFor(kParts, count < 1 << 12 ? kParts : 1, [&](unsigned, uint64_t part, uint64_t end) {
    withKeys([&]<uint32_t kKeys>() {
      for (; part < end; ++part) {
        const std::byte** const rows = sorted.data() + begins[part];
        const uint64_t n = begins[part + 1] - begins[part];
        Groups<kKeys> groups(*this, n);
        bool fits = true;
        for (uint64_t i = 0; i < n; ++i) {
          auto* const row = const_cast<std::byte*>(rows[i]); // it belongs to this store
          if (groups.add(row, fits, [&] { return row; })) rows[sizes[part]++] = row;
        }
        if (!fits) fits_.store(false, std::memory_order_relaxed);
      }
    });
  });
  return keep(std::move(sorted), begins, sizes);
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

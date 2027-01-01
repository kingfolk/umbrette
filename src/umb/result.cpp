#include "umb/result.h"

#include <algorithm>
#include <cstring>

#include "umb/hash_table.h"

namespace umb {

namespace {

struct RowRef {
  const std::byte* data;
  uint64_t position; // among the groups
};

template <class N>
uint64_t read(const std::byte* at) {
  N value;
  std::memcpy(&value, at, sizeof value);
  return value;
}

uint64_t valueOf(const OutputStep::Field& f, RowRef row, uint32_t rowsAt) {
  switch (f.kind) {
  case OutputStep::Field::Kind::Stored:
    switch (f.bytes) {
    case 1: return read<uint8_t>(row.data + f.offset);
    case 2: return read<uint16_t>(row.data + f.offset);
    case 4: return read<uint32_t>(row.data + f.offset);
    default: return read<uint64_t>(row.data + f.offset);
    }
  case OutputStep::Field::Kind::Average:
    return std::bit_cast<uint64_t>(static_cast<double>(read<uint64_t>(row.data + f.offset)) /
                                   static_cast<double>(read<uint64_t>(row.data + rowsAt)) / f.unit);
  case OutputStep::Field::Kind::GroupKey: return f.lo + row.position / f.below % f.width;
  }
  return 0;
}

/// The best rows so far: a heap whose front is the worst of them.
class TopRows {
public:
  TopRows(const OutputStep& step, uint64_t limit) : before_{&step}, limit_(limit) {}

  void offer(RowRef row) {
    if (!limit_) return;
    const Candidate c{row, before_.step->order.empty() ? 0 : before_.key(0, row)};
    if (rows_.size() == limit_) {
      if (!before_(c, rows_.front())) return; // nearly always
      std::ranges::pop_heap(rows_, before_);
      rows_.pop_back();
    }
    rows_.push_back(c);
    std::ranges::push_heap(rows_, before_);
  }
  void add(const TopRows& other) {
    for (const Candidate& c : other.rows_) offer(c.row);
  }
  std::vector<RowRef> sorted() && {
    std::ranges::sort_heap(rows_, before_);
    std::vector<RowRef> rows;
    for (const Candidate& c : rows_) rows.push_back(c.row);
    return rows;
  }

private:
  struct Candidate {
    RowRef row;
    uint64_t first; // its first key, which is enough to turn down almost every row
  };
  struct Before {
    const OutputStep* step;
    /// Smaller is better. There are no negative values, so doubles have the order of their bits.
    uint64_t key(size_t i, RowRef row) const {
      const OutputStep::Order& o = step->order[i];
      const uint64_t value = valueOf(o.field, row, step->rowsAt);
      return o.descending ? ~value : value;
    }
    bool operator()(const Candidate& a, const Candidate& b) const {
      if (a.first != b.first) return a.first < b.first;
      for (size_t i = 1; i < step->order.size(); ++i)
        if (const uint64_t x = key(i, a.row), y = key(i, b.row); x != y) return x < y;
      return false;
    }
  };

  Before before_;
  uint64_t limit_;
  std::vector<Candidate> rows_;
};

} // namespace

Result OutputStep::run(const std::byte* state, WorkerPool& pool) const {
  const auto* table = reinterpret_cast<const HashTableBase*>(state + offset);
  /// Calls f(row) for the rows at positions [from, to) that exist.
  const auto forEachRow = [&](uint64_t from, uint64_t to, auto&& f) {
    const auto offer = [&](const std::byte* data, const std::byte* end, uint32_t step, uint64_t position) {
      for (; data != end; data += step, ++position)
        if (read<uint64_t>(data + rowsAt)) f(RowRef{data, position});
    };
    switch (source) {
    case Source::Single: f(RowRef{state, 0}); break;
    case Source::Groups: offer(state + offset + from * stride, state + offset + to * stride, stride, from); break;
    case Source::Entries: table->forEachRange(from, to, [&](const std::byte* first, const std::byte* last) { offer(first, last, table->stride, 0); });
    }
  };
  const auto batchOf = [&](const std::vector<RowRef>& rows) {
    Batch batch(columns.size(), rows.size());
    for (size_t i = 0; i < columns.size(); ++i) {
      const std::span<uint64_t> values = batch.column(i);
      for (size_t row = 0; row < rows.size(); ++row) {
        values[row] = valueOf(columns[i], rows[row], rowsAt);
        if (columns[i].nullable && !read<uint64_t>(rows[row].data + rowsAt)) batch.setNull(i, row);
      }
    }
    return batch;
  };
  const uint64_t positions = source == Source::Single ? 1 : source == Source::Groups ? count : table->size();
  constexpr uint64_t kGrain = 4096;

  Result result{{types.begin(), types.end()}, {}};
  if (limit) {
    struct alignas(kCacheLine) Local {
      TopRows rows;
    };
    std::vector<Local> locals(pool.size(), Local{TopRows(*this, *limit)});
    pool.parallelFor(positions, kGrain, [&](unsigned worker, uint64_t begin, uint64_t end) {
      forEachRow(begin, end, [&, &top = locals[worker].rows](RowRef row) { top.offer(row); });
    });
    for (size_t worker = 1; worker < locals.size(); ++worker) locals[0].rows.add(locals[worker].rows);
    if (const auto rows = std::move(locals[0].rows).sorted(); !rows.empty()) result.batches.push_back(batchOf(rows));
    return result;
  }
  result.batches.resize(positions / kGrain + 1, Batch(columns.size(), 0));
  pool.parallelFor(positions, kGrain, [&](unsigned, uint64_t begin, uint64_t end) {
    std::vector<RowRef> rows;
    forEachRow(begin, end, [&](RowRef row) { rows.push_back(row); });
    result.batches[begin / kGrain] = batchOf(rows);
  });
  std::erase_if(result.batches, [](const Batch& b) { return b.rows() == 0; });
  return result;
}

} // namespace umb

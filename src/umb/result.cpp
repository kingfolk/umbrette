#include "umb/result.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <compare>
#include <cstring>
#include <format>

#include "umb/dense_table.h"
#include "umb/hash_table.h"

namespace umb {

namespace {

template <class N>
N read(const std::byte* at) {
  N value;
  std::memcpy(&value, at, sizeof value);
  return value;
}

uint64_t readBytes(const std::byte* at, uint8_t bytes) {
  switch (bytes) {
  case 1: return read<uint8_t>(at);
  case 2: return read<uint16_t>(at);
  case 4: return read<uint32_t>(at);
  default: return read<uint64_t>(at);
  }
}

/// Reads the values of rows.
class Reader {
public:
  Reader(const OutputStep& step, const std::byte* state, std::span<const TableData> tables)
      : groups_(step.source.begin(state)), stride_(step.source.stride), tables_(tables) {}

  /// What is kept for the value, which has the same order as the values unless it is Negated. Zero stands for null if
  /// the field is nullable. Not for Wide and Average.
  uint64_t stored(const OutputStep::Field& f, const std::byte* row) const {
    if (f.kind != OutputStep::Field::Kind::GroupKey) return readBytes(row + f.offset, f.bytes);
    return static_cast<uint64_t>(row - groups_) / stride_ / f.below % f.width;
  }
  bool isNull(const OutputStep::Field& f, const std::byte* row) const {
    return (f.nullable && !stored(f, row)) || (f.countAt != OutputStep::kNever && !read<uint64_t>(row + f.countAt));
  }
  /// Of a row where it is not null. For text, the number of its row.
  __int128 number(const OutputStep::Field& f, const std::byte* row) const {
    switch (f.kind) {
    case OutputStep::Field::Kind::Wide: return read<__int128>(row + f.offset);
    case OutputStep::Field::Kind::Average: return std::bit_cast<int64_t>(average(f, row));
    case OutputStep::Field::Kind::Negated: return static_cast<int64_t>(static_cast<uint64_t>(f.base) - stored(f, row));
    default: return static_cast<int64_t>(stored(f, row) + static_cast<uint64_t>(f.base));
    }
  }
  std::string_view text(const Type& type, uint64_t row) const {
    const auto* begins = static_cast<const uint32_t*>(tables_[type.table].columns[type.column]);
    return {reinterpret_cast<const char*>(begins) + begins[row], begins[row + 1] - begins[row]};
  }

private:
  double average(const OutputStep::Field& f, const std::byte* row) const {
    const double sum = f.real          ? read<double>(row + f.offset)
                       : f.bytes == 16 ? static_cast<double>(read<__int128>(row + f.offset))
                                       : static_cast<double>(read<int64_t>(row + f.offset));
    return sum / static_cast<double>(read<uint64_t>(row + f.countAt)) / f.unit;
  }
  const std::byte* const groups_;
  const uint32_t stride_;
  const std::span<const TableData> tables_;
};

/// Compares rows as `order` says. Each row gets a number that has as many of the columns as fit, one after the other, so
/// that the rows themselves are only needed to compare those with the same number.
class Ranking {
public:
  using Key = unsigned __int128;
  Ranking(const OutputStep& step, const Reader& reader) : order_(step.order), reader_(&reader) {
    unsigned left = 128;
    for (const OutputStep::Order& o : order_) {
      const OutputStep::Field& f = o.field;
      Part part{&o, 64, f.nullable || f.countAt != OutputStep::kNever, Form::Signed};
      if (f.type.kind == Type::Kind::Text) {
        if (left < 9) break;
        part.bits = static_cast<uint8_t>((left - 1) / 8 * 8), part.nulls = true, part.form = Form::Text; // as many bytes as fit
      } else if (f.type.kind == Type::Kind::Double) {
        part.form = Form::Double;
      } else if (f.kind == OutputStep::Field::Kind::Wide) {
        part.bits = 127, part.form = Form::Wide; // no value comes near the ends
      } else if (f.kind == OutputStep::Field::Kind::GroupKey) {
        part.bits = static_cast<uint8_t>(std::max(std::bit_width(f.width - 1), 1)), part.form = Form::Stored;
      } else if (f.bytes < sizeof(uint64_t)) {
        part.bits = static_cast<uint8_t>(8 * f.bytes), part.form = f.kind == OutputStep::Field::Kind::Negated ? Form::Negated : Form::Stored;
      }
      if (part.bits + part.nulls > left) break;
      left -= part.bits + part.nulls;
      parts_.push_back(part);
      if (part.form == Form::Text) break; // what follows matters only if the whole strings are equal
      ++complete_;
    }
  }

  Key key(const std::byte* row) const {
    Key key = 0;
    for (const Part& p : parts_) key = (p.bits + p.nulls == 128 ? 0 : key << (p.bits + p.nulls)) | keyOf(p, row);
    return key;
  }
  /// For two rows with the same key.
  bool isBefore(const std::byte* a, const std::byte* b) const {
    for (size_t i = complete_; i < order_.size(); ++i) {
      const OutputStep::Order& o = order_[i];
      const bool x = reader_->isNull(o.field, a), y = reader_->isNull(o.field, b);
      if (x != y) return x == o.nullsFirst;
      if (x) continue;
      if (const auto order = compare(o.field, a, b); order != 0) return (order < 0) != o.descending;
    }
    return false;
  }

private:
  enum class Form : uint8_t { Stored, Negated, Signed, Wide, Double, Text };
  struct Part {
    const OutputStep::Order* order;
    uint8_t bits; // of a value
    bool nulls;   // and one more for null
    Form form;
  };

  /// A double as a number with the same order.
  static uint64_t rankOf(__int128 number) {
    constexpr uint64_t kSign = uint64_t{1} << 63;
    const auto bits = static_cast<uint64_t>(number);
    return bits == kSign ? kSign : bits & kSign ? ~bits : bits | kSign; // -0 equals 0
  }
  Key keyOf(const Part& p, const std::byte* row) const {
    const OutputStep::Field& f = p.order->field;
    const Key most = (Key{1} << p.bits) - 1;
    if (p.nulls && reader_->isNull(f, row)) return p.order->nullsFirst ? 0 : 2 * most + 1;
    Key v = 0;
    switch (p.form) {
    case Form::Stored: v = reader_->stored(f, row); break;
    case Form::Negated: v = most - reader_->stored(f, row); break;
    case Form::Signed: v = static_cast<uint64_t>(reader_->number(f, row)) ^ uint64_t{1} << 63; break;
    case Form::Wide: v = static_cast<Key>(reader_->number(f, row)) + (Key{1} << 126); break;
    case Form::Double: v = rankOf(reader_->number(f, row)); break;
    case Form::Text: {
      const std::string_view s = textOf(f, row);
      for (size_t i = 0; i < p.bits / 8u; ++i) v = v << 8 | (i < s.size() ? static_cast<unsigned char>(s[i]) : 0u);
    }
    }
    return (p.order->descending ? most - v : v) + p.nulls;
  }
  std::string_view textOf(const OutputStep::Field& f, const std::byte* row) const { return reader_->text(f.type, static_cast<uint64_t>(reader_->number(f, row))); }
  std::strong_ordering compare(const OutputStep::Field& f, const std::byte* a, const std::byte* b) const {
    if (f.type.kind == Type::Kind::Text) return textOf(f, a) <=> textOf(f, b);
    const __int128 x = reader_->number(f, a), y = reader_->number(f, b);
    if (f.type.kind == Type::Kind::Double) return rankOf(x) <=> rankOf(y);
    return x <=> y;
  }

  std::span<const OutputStep::Order> order_;
  const Reader* reader_;
  std::vector<Part> parts_;
  size_t complete_ = 0; // so many columns are in the key as a whole
};

/// The best rows so far: a heap whose front is the worst of them.
class TopRows {
public:
  TopRows(const Ranking& ranking, uint64_t limit) : before_{&ranking}, limit_(limit) {}

  void offer(const std::byte* row) {
    if (!limit_) return;
    const Candidate c{row, before_.ranking->key(row)};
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
  std::vector<const std::byte*> sorted(uint64_t skip) && {
    std::ranges::sort_heap(rows_, before_);
    std::vector<const std::byte*> rows;
    for (const Candidate& c : std::span(rows_).subspan(std::min<uint64_t>(skip, rows_.size()))) rows.push_back(c.row);
    return rows;
  }

private:
  struct Candidate {
    const std::byte* row;
    Ranking::Key key; // nearly always enough to turn the row down
  };
  struct Before {
    const Ranking* ranking;
    bool operator()(const Candidate& a, const Candidate& b) const { return a.key != b.key ? a.key < b.key : ranking->isBefore(a.row, b.row); }
  };

  Before before_;
  uint64_t limit_;
  std::vector<Candidate> rows_;
};

constexpr uint64_t kGrain = 4096;

} // namespace

const std::byte* RowSource::begin(const std::byte* state) const {
  return kind == Kind::Dense ? reinterpret_cast<const DenseTableBase*>(state + offset)->access.entries : state + offset;
}

uint64_t RowSource::positions(const std::byte* state) const {
  switch (kind) {
  case Kind::Single: return 1;
  case Kind::Groups: return count;
  case Kind::Dense: return reinterpret_cast<const DenseTableBase*>(state + offset)->access.count;
  case Kind::Entries: return reinterpret_cast<const HashTableBase*>(state + offset)->size();
  case Kind::Rows: return reinterpret_cast<const RowStore*>(state + offset)->rows().size();
  }
  return 0;
}

template <class F>
void RowSource::forEach(const std::byte* state, uint64_t from, uint64_t to, F&& f) const {
  const auto offer = [&](const std::byte* data, const std::byte* end, uint32_t step) {
    for (; data != end; data += step)
      if (rowsAt == UINT32_MAX || read<uint64_t>(data + rowsAt)) f(data);
  };
  switch (kind) {
  case Kind::Single: f(state); break;
  case Kind::Groups:
  case Kind::Dense: {
    const std::byte* const first = begin(state);
    offer(first + from * stride, first + to * stride, stride);
    break;
  }
  case Kind::Entries: {
    const auto* table = reinterpret_cast<const HashTableBase*>(state + offset);
    table->forEachRange(from, to, [&](const std::byte* first, const std::byte* last) { offer(first, last, table->stride); });
    break;
  }
  case Kind::Rows: {
    const auto* rows = reinterpret_cast<const RowStore*>(state + offset)->rows().data();
    for (; from < to; ++from) f(rows[from]);
  }
  }
}

uint64_t RowSource::largest(const std::byte* state, uint32_t field, WorkerPool& pool) const {
  std::atomic<uint64_t> all = 0;
  pool.parallelFor(positions(state), kGrain, [&](unsigned, uint64_t from, uint64_t to) {
    uint64_t most = 0;
    forEach(state, from, to, [&](const std::byte* row) { most = std::max(most, read<uint64_t>(row + field)); });
    for (uint64_t known = all.load(std::memory_order_relaxed); known < most && !all.compare_exchange_weak(known, most, std::memory_order_relaxed);) {}
  });
  return all;
}

std::vector<const std::byte*> OutputStep::topRows(const std::byte* state, std::span<const TableData> tables, WorkerPool& pool) const {
  const Reader reader(*this, state, tables);
  const Ranking ranking(*this, reader);
  const uint64_t positions = source.positions(state);
  const uint64_t wanted = limit && *limit <= UINT64_MAX - skip ? *limit + skip : UINT64_MAX;
  if (wanted >= positions / 8 && positions > kGrain) { // most rows stay, so sort them all
    std::vector<const std::byte*> rows;
    source.forEach(state, 0, positions, [&](const std::byte* row) { rows.push_back(row); });
    if (!order.empty()) {
      const uint64_t size = rows.size(), part = size / pool.size() + 1;
      std::vector<std::pair<Ranking::Key, const std::byte*>> keyed(size);
      const auto less = [&](const auto& a, const auto& b) { return a.first != b.first ? a.first < b.first : ranking.isBefore(a.second, b.second); };
      pool.parallelFor(size, part, [&](unsigned, uint64_t begin, uint64_t end) {
        for (; begin < end; begin += part) {
          const uint64_t last = std::min(begin + part, size);
          for (uint64_t i = begin; i < last; ++i) keyed[i] = {ranking.key(rows[i]), rows[i]};
          std::sort(keyed.begin() + static_cast<ptrdiff_t>(begin), keyed.begin() + static_cast<ptrdiff_t>(last), less);
        }
      });
      for (uint64_t width = part; width < size; width *= 2)
        pool.parallelFor(size, 2 * width, [&](unsigned, uint64_t begin, uint64_t end) {
          for (; begin < end; begin += 2 * width) {
            const auto at = [&](uint64_t i) { return keyed.begin() + static_cast<ptrdiff_t>(std::min(i, size)); };
            std::inplace_merge(at(begin), at(begin + width), at(begin + 2 * width), less);
          }
        });
      for (uint64_t i = 0; i < size; ++i) rows[i] = keyed[i].second;
    }
    rows.erase(rows.begin(), rows.begin() + static_cast<ptrdiff_t>(std::min<uint64_t>(skip, rows.size())));
    if (limit && rows.size() > *limit) rows.resize(*limit);
    return rows;
  }
  struct alignas(kCacheLine) Local {
    TopRows rows;
  };
  std::vector<Local> locals(pool.size(), Local{TopRows(ranking, wanted)});
  pool.parallelFor(positions, kGrain, [&](unsigned worker, uint64_t begin, uint64_t end) {
    source.forEach(state, begin, end, [&top = locals[worker].rows](const std::byte* row) { top.offer(row); });
  });
  for (size_t worker = 1; worker < locals.size(); ++worker) locals[0].rows.add(locals[worker].rows);
  return std::move(locals[0].rows).sorted(skip);
}

RowList OutputStep::list(const std::byte* state, std::span<const TableData> tables, WorkerPool& pool) const {
  if (limit || !order.empty()) {
    const auto rows = topRows(state, tables, pool);
    RowList all(rows.size());
    std::ranges::copy(rows, all.data());
    return all;
  }
  const uint64_t positions = source.positions(state);
  RowList all(positions);
  uint64_t n = 0;
  source.forEach(state, 0, positions, [&](const std::byte* row) { all.data()[n++] = row; });
  all.shrink(n);
  return all;
}

Result OutputStep::run(const std::byte* state, std::span<const TableData> tables, WorkerPool& pool) const {
  const Reader reader(*this, state, tables);
  const auto batchOf = [&](std::span<const std::byte* const> rows) {
    Batch batch(columns.size(), rows.size());
    for (size_t i = 0; i < columns.size(); ++i) {
      const Field& f = columns[i];
      const bool mayBeNull = f.nullable || f.countAt != kNever;
      if (!mayBeNull && f.kind == Field::Kind::Stored && f.type.kind != Type::Kind::Text) { // nearly always
        const std::span<uint64_t> values = batch.column(i);
        for (size_t row = 0; row < rows.size(); ++row) values[row] = readBytes(rows[row] + f.offset, f.bytes) + static_cast<uint64_t>(f.base);
        continue;
      }
      for (size_t row = 0; row < rows.size(); ++row) {
        if (mayBeNull && reader.isNull(f, rows[row])) batch.setNull(i, row);
        else if (f.type.kind == Type::Kind::Text) batch.setText(i, row, reader.text(f.type, static_cast<uint64_t>(reader.number(f, rows[row]))));
        else batch.setNumber(i, row, reader.number(f, rows[row]));
      }
    }
    return batch;
  };

  Result result{{types.begin(), types.end()}, {}};
  if (limit || !order.empty()) {
    const auto rows = topRows(state, tables, pool);
    result.batches.resize(rows.empty() ? 0 : (rows.size() - 1) / kGrain + 1, Batch(columns.size(), 0));
    pool.parallelFor(rows.size(), kGrain, [&](unsigned, uint64_t begin, uint64_t end) {
      for (; begin < end; begin += kGrain) result.batches[begin / kGrain] = batchOf(std::span(rows).subspan(begin, std::min(kGrain, end - begin)));
    });
    return result;
  }
  const uint64_t positions = source.positions(state);
  result.batches.resize(positions / kGrain + 1, Batch(columns.size(), 0));
  pool.parallelFor(positions, kGrain, [&](unsigned, uint64_t begin, uint64_t end) {
    std::vector<const std::byte*> rows;
    source.forEach(state, begin, end, [&](const std::byte* row) { rows.push_back(row); });
    result.batches[begin / kGrain] = batchOf(rows);
  });
  std::erase_if(result.batches, [](const Batch& b) { return b.rows() == 0; });
  return result;
}

namespace {
/// A number with a sign and `scale` digits behind the point.
std::string printNumber(__int128 value, unsigned scale) {
  const bool negative = value < 0;
  auto rest = static_cast<unsigned __int128>(value);
  if (negative) rest = -rest;
  std::string digits;
  do digits += static_cast<char>('0' + static_cast<int>(rest % 10));
  while (rest /= 10);
  while (digits.size() <= scale) digits += '0';
  if (scale) digits.insert(scale, 1, '.');
  if (negative) digits += '-';
  return {digits.rbegin(), digits.rend()};
}
std::string print(const Batch& batch, size_t column, uint64_t row, const Type& type) {
  const uint64_t raw = batch.column(column)[row];
  switch (type.kind) {
  case Type::Kind::Decimal: return printNumber(batch.number(column, row), type.scale);
  case Type::Kind::Text: return std::string(batch.text(column, row));
  case Type::Kind::Date: return toString(Date{raw});
  case Type::Kind::Char: return {static_cast<char>(raw)};
  case Type::Kind::Balance: return toString(Balance{raw});
  case Type::Kind::Enum: return std::string(type.names->at(raw));
  case Type::Kind::Double: return std::format("{:.6f}", std::bit_cast<double>(raw));
  case Type::Kind::Bool: return raw ? "true" : "false";
  default: return std::to_string(raw);
  }
}
} // namespace

Lines printResult(const Result& result, WorkerPool& pool) {
  Lines all;
  for (const Batch& batch : result.batches) {
    const uint64_t first = all.size();
    all.resize(first + batch.rows());
    constexpr uint64_t kGrain = 1 << 8;
    pool.parallelFor(batch.rows(), kGrain, [&](unsigned, uint64_t begin, uint64_t end) {
      for (; begin < end; ++begin)
        for (size_t i = 0; i < result.types.size(); ++i) {
          if (i) all[first + begin] += '|';
          all[first + begin] += batch.isNull(i, begin) ? "NULL" : print(batch, i, begin, result.types[i]);
        }
    });
  }
  return all;
}

} // namespace umb

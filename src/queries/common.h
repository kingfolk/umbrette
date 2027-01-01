#pragma once
// Parts that several queries share.
#include <algorithm>
#include <format>

#include "queries/program.h"

namespace umb {

/// Entry of a table that says which keys are in a set.
template <class Table>
struct Member {
  using Key = umb::Key<Table>;
  Stored<Flag, uint8_t> yes;
};

/// The nation of a supplier or customer, or of a nation itself. Nothing if it is not wanted.
template <class Table>
struct InNation {
  using Key = umb::Key<Table>;
  Stored<Maybe<NationName>, uint8_t> nation;
};

/// l_extendedprice * (1 - l_discount)
template <class State>
Val<Dec<4>> discountedPrice(const Scan<Lineitem, State>& s) {
  return s[Lineitem::extendedprice] * (1.00_dec - s[Lineitem::discount]);
}

/// Fills State::nations with all nations, or with those of one region.
template <class State>
void addNations(Program<State>& p, const Tpch& t) {
  p.reserve(&State::nations, t.nation, Nation::nationkey);
  p.scan(t.nation, [](auto s) {
    s.at(&State::nations, s[Nation::nationkey]).set(&InNation<Nation>::nation, just(s[Nation::name]));
  });
}
template <class State>
void addNations(Program<State>& p, const Tpch& t, RegionName region) {
  p.reserve(&State::regions, t.region, Region::regionkey);
  p.scan(t.region, [&](auto s) {
    s.filter(s[Region::name] == region);
    s.at(&State::regions, s[Region::regionkey]).mark(&Member<Region>::yes);
  });
  p.reserve(&State::nations, t.nation, Nation::nationkey);
  p.scan(t.nation, [](auto s) {
    s.filter(s.at(&State::regions, s[Nation::regionkey]).marked(&Member<Region>::yes));
    s.at(&State::nations, s[Nation::nationkey]).set(&InNation<Nation>::nation, just(s[Nation::name]));
  });
}
/// Only one nation.
template <class State>
void addNation(Program<State>& p, const Tpch& t, NationName nation) {
  p.reserve(&State::nations, t.nation, Nation::nationkey);
  p.scan(t.nation, [&](auto s) {
    s.filter(s[Nation::name] == nation);
    s.at(&State::nations, s[Nation::nationkey]).set(&InNation<Nation>::nation, just(s[Nation::name]));
  });
}

/// Fills `to` with the suppliers or customers from State::nations.
template <class State, class Table>
void addFromNations(Program<State>& p, const TableView<Table>& table, const Column<Table, Key<Table>, uint32_t>& key,
                    DenseTable<InNation<Table>> State::*to) {
  p.reserve(to, table, key);
  p.scan(table, [&](auto s) {
    const auto nation = s.at(&State::nations, s[Table::nationkey]).get(&InNation<Nation>::nation);
    s.filter(has(nation));
    s.at(to, s[key]).set(&InNation<Table>::nation, nation);
  });
}

/// The rows that f(begin, end, rows) appends for blocks of [0, items), on all cores and in any order. `rows` is
/// what the worker has collected so far, so `f` may also drop some of them.
template <class T, class F>
std::vector<T> collect(WorkerPool& pool, uint64_t items, F&& f) {
  struct alignas(kCacheLine) Local {
    std::vector<T> rows;
  };
  std::vector<Local> locals(pool.size());
  constexpr uint64_t kGrain = 1 << 12;
  pool.parallelFor(items, kGrain, [&](unsigned worker, uint64_t begin, uint64_t end) { f(begin, end, locals[worker].rows); });
  std::vector<T> all = std::move(locals[0].rows);
  for (size_t worker = 1; worker < locals.size(); ++worker) all.insert(all.end(), locals[worker].rows.begin(), locals[worker].rows.end());
  return all;
}

/// Sorts on all cores: first runs of rows, which are then merged in pairs. No two rows may be equal.
template <class T, class Before = std::ranges::less>
void sortRows(WorkerPool& pool, std::vector<T>& rows, Before before = {}) {
  constexpr uint64_t kMinRun = 1 << 11;
  const uint64_t count = rows.size();
  uint64_t run = pool.size() == 1 ? count : std::max(kMinRun, count / (2 * pool.size()) + 1);
  const auto at = [&](uint64_t row) { return rows.begin() + static_cast<ptrdiff_t>(std::min(row, count)); };
  pool.parallelFor(count ? (count - 1) / run + 1 : 0, 1, [&](unsigned, uint64_t i, uint64_t end) {
    for (; i < end; ++i) std::sort(at(i * run), at((i + 1) * run), before);
  });
  for (; run < count; run *= 2)
    pool.parallelFor((count - 1) / (2 * run) + 1, 1, [&](unsigned, uint64_t i, uint64_t end) {
      for (; i < end; ++i) std::inplace_merge(at(2 * i * run), at((2 * i + 1) * run), at((2 * i + 2) * run), before);
    });
}

/// The result with a line for each row, on all cores.
template <class T, class F>
Lines printLines(WorkerPool& pool, const std::vector<T>& rows, F&& line) {
  Lines lines(rows.size());
  constexpr uint64_t kGrain = 1 << 8;
  pool.parallelFor(rows.size(), kGrain, [&](unsigned, uint64_t begin, uint64_t end) {
    for (; begin < end; ++begin) lines[begin] = line(rows[begin]);
  });
  return lines;
}

/// Sorts by the given function and drops what comes after the first `limit` rows.
template <class T, class Before>
void sortAndLimit(std::vector<T>& rows, size_t limit, Before&& before) {
  const auto end = rows.begin() + static_cast<ptrdiff_t>(std::min(limit, rows.size()));
  std::ranges::partial_sort(rows, end, before);
  rows.erase(end, rows.end());
}

/// A date as a SQL literal.
inline std::string sqlDate(Date d) { return std::format("DATE '{}'", toString(d)); }

} // namespace umb

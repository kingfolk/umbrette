#include "queries/program.h"

#include <bit>
#include <format>

#include "queries/common.h"

namespace umb {

TpchColumns& TpchColumns::operator|=(const TpchColumns& o) {
  region |= o.region;
  nation |= o.nation;
  supplier |= o.supplier;
  customer |= o.customer;
  part |= o.part;
  partsupp |= o.partsupp;
  orders |= o.orders;
  lineitem |= o.lineitem;
  return *this;
}

TpchFiles::TpchFiles(const std::filesystem::path& dir, const TpchColumns& c)
    : region_(dir, c.region), nation_(dir, c.nation), supplier_(dir, c.supplier), customer_(dir, c.customer), part_(dir, c.part),
      partsupp_(dir, c.partsupp), orders_(dir, c.orders), lineitem_(dir, c.lineitem) {}

Tpch TpchFiles::view() const {
  return {region_.view(), nation_.view(), supplier_.view(), customer_.view(),
          part_.view(),   partsupp_.view(), orders_.view(), lineitem_.view()};
}

std::array<TableData, kTables.size()> tableData(const Tpch& t) {
  std::array<TableData, kTables.size()> all;
  const auto add = [&]<class Table>(const TableView<Table>& view) { all[kTableNumber<Table>] = {view.pointers(), view.rows()}; };
  add(t.region), add(t.nation), add(t.supplier), add(t.customer), add(t.part), add(t.partsupp), add(t.orders), add(t.lineitem);
  return all;
}

namespace {
std::string print(const Type& type, uint64_t raw) {
  switch (type.kind) {
  case Type::Kind::Decimal: return toString(raw, type.scale);
  case Type::Kind::Date: return toString(Date{raw});
  case Type::Kind::Char: return {static_cast<char>(raw)};
  case Type::Kind::Balance: return toString(Balance{raw});
  case Type::Kind::Enum: return std::string(type.names->at(raw));
  case Type::Kind::Double: return std::format("{:.6f}", std::bit_cast<double>(raw));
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
          all[first + begin] += batch.isNull(i, begin) ? "NULL" : print(result.types[i], batch.column(i)[begin]);
        }
    });
  }
  return all;
}

std::span<const Query> tpchQueries() {
  static const Query kQueries[]{q1(),  q2(),  q3(),  q4(),  q5(),  q6(),  q7(),  q8(),  q9(),  q10(), q11(),
                                q12(), q13(), q14(), q15(), q16(), q17(), q18(), q19(), q20(), q21(), q22()};
  return kQueries;
}

std::span<const Query> layoutQueries() {
  static const Query kQueries[]{q1Layout(), q3Layout(), q6Layout()};
  return kQueries;
}

std::span<const Query> planQueries() {
  static const Query kQueries[]{q1Plan(), q3Plan(), q6Plan()};
  return kQueries;
}

} // namespace umb

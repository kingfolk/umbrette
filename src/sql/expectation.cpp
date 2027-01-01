#include "sql/expectation.h"

#include <algorithm>

namespace umb::sql {

using Kind = Ex::Kind;

std::vector<Expectation> Expectation::of(const Query& query) {
  std::vector<Expectation> all;
  if (query.slots.empty()) return all;
  for (const Ex* e : query.expressions.all()) {
    if (e->kind != Kind::Binary || (e->binary != BinaryOp::Less && e->binary != BinaryOp::LessEqual && e->binary != BinaryOp::Equal)) continue;
    const bool isLower = e->a->kind == Kind::Parameter;
    const Ex *const parameter = isLower ? e->a : e->b, *const column = isLower ? e->b : e->a;
    if (parameter->kind != Kind::Parameter) continue;
    const auto& sample = query.sampleOf(column);
    if (!sample) continue;
    const Table& from = *query.tables[query.relations[column->relation]->table].table();
    if (e->binary == BinaryOp::Equal && from.schema().columns[column->column].unique) continue; // one row at most, whatever the value is
    auto table = std::ranges::find(all, column->relation, &Expectation::relation_);
    if (table == all.end()) table = all.insert(table, Expectation()), table->relation_ = column->relation;
    auto& columns = table->columns_;
    auto known = std::ranges::find(columns, sample, &Column::sample);
    if (known == columns.end()) known = columns.insert(known, {sample, column->lo, column->hi, static_cast<double>(from.distinct(column->column)), {}});
    known->conditions.push_back({e->binary, isLower, parameter->column});
  }
  return all;
}

double Expectation::share(std::span<const plan::ParameterValue> values) const {
  double all = 1;
  for (const Column& c : columns_) {
    size_t from = 0, to = c.sample->count(); // in the sample
    const double width = static_cast<double>(c.hi) - static_cast<double>(c.lo) + 1;
    double lo = 0, hi = width, equal = 1; // how far from the smallest value
    for (const Condition& condition : c.conditions) {
      const auto [value, null] = values[condition.slot];
      if (null) return 0;
      const double distance = static_cast<double>(value) - static_cast<double>(c.lo);
      if (condition.op == BinaryOp::Equal) {
        from = std::max(from, c.sample->below(value, false)), to = std::min(to, c.sample->below(value, true));
        equal = distance >= 0 && distance < width ? 1 / c.distinct : 0;
      } else if (const bool inclusive = condition.op == BinaryOp::LessEqual; condition.isLower) {
        from = std::max(from, c.sample->below(value, !inclusive)), lo = std::max(lo, distance + !inclusive);
      } else {
        to = std::min(to, c.sample->below(value, inclusive)), hi = std::min(hi, distance + inclusive);
      }
    }
    const double usual = std::min(equal, std::max(hi - lo, 0.) / width) * (1 - c.sample->share(c.sample->nulls));
    all *= c.sample->share(to > from ? to - from : 0, usual);
  }
  return all;
}

} // namespace umb::sql

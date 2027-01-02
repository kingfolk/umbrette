// What a query says about its relations: which columns of theirs are different in each row, and what follows from what.
#include <algorithm>
#include <utility>

#include "sql/bound.h"

namespace umb::sql {

using Exs = std::pmr::vector<const Ex*>;

Relation* Query::addRelation(Block* block) {
  if (relations.size() == 64) throw SqlError("the query has more than 64 tables");
  auto* r = new (arena->allocate(sizeof(Relation), alignof(Relation))) Relation{.id = static_cast<uint32_t>(relations.size()), .name = {}, .on = Exs(arena)};
  relations.push_back(r);
  block->relations.push_back(r);
  block->ids |= r->bit();
  return r;
}

const Ex* Query::numbered(const Ex* text, const std::function<uint32_t(const Table&, uint32_t)>& columnFor) {
  if (text->type.kind != Type::Kind::Text || text->kind != Ex::Kind::Column) return text;
  const Relation& r = *relations[text->relation];
  if (r.block) {
    const Ex* inner = numbered(r.block->select[text->column], columnFor);
    r.block->select.push_back(inner);
    r.block->names.push_back("");
    return expressions.column(r.id, static_cast<uint32_t>(r.block->select.size() - 1), inner->type, text->nullable, inner->lo, inner->hi);
  }
  PinnedTable& table = tables[r.table];
  const uint32_t column = columnFor(*table.table(), text->column);
  const ColumnSchema& s = table.need(column);
  return expressions.column(r.id, column, s.type, text->nullable, 0, s.base + static_cast<int64_t>(s.max));
}
const Ex* Query::ranked(const Ex* text) {
  return numbered(text, [](const Table& t, uint32_t c) { return t.ranked(c); });
}
const Ex* Query::partOf(const Ex* text, uint32_t from, uint32_t length) {
  return numbered(text, [&](const Table& t, uint32_t c) { return t.part(c, from, length); });
}

std::shared_ptr<const Table> Query::tableWith(const Dictionary& names) const {
  for (const PinnedTable& t : tables)
    for (uint32_t c = 0; c < t.table()->columns(); ++c)
      if (t.has(c) && t.table()->schema().columns[c].type.names == &names) return t.table();
  return nullptr;
}
const std::shared_ptr<const ColumnSample>& Query::sampleOf(const Ex* e) const {
  static const std::shared_ptr<const ColumnSample> kNone;
  if (e->kind != Ex::Kind::Column || e->column == Ex::kFound) return kNone;
  const Relation& r = *relations[e->relation];
  return r.block ? kNone : tables[r.table].table()->sample(e->column);
}
const Query::Change& Query::changed(const Dictionary& names, const StringChange& change) {
  for (const Change& c : changes_)
    if (c.names == &names && c.change == change) return c;
  const auto table = tableWith(names), other = change.to ? tableWith(*change.to) : nullptr;
  const auto strings = table && !change.to == !other ? table->changed(names, change, other) : std::make_shared<const NewStrings>(umb::changed(names, change));
  owners.push_back(strings);
  const auto* by = new (arena->allocate(sizeof(plan::Translation), alignof(plan::Translation))) plan::Translation{.first = 0, .numbers = strings->numbers, .largest = strings->largest};
  return changes_.emplace_back(Change{&names, change, by, strings->names ? strings->names->dictionary() : nullptr});
}

void Query::forEachUnique(const Relation& r, const std::function<void(std::span<const Ex* const>)>& f) {
  Exs columns(arena);
  const auto add = [&](uint32_t c, const Type& type, bool nullable, int64_t lo, int64_t hi) { columns.push_back(expressions.column(r.id, c, type, nullable || r.join == Join::Outer, lo, hi)); };
  if (!r.block) {
    const Table& table = *tables[r.table].table();
    for (const auto& set : table.uniques()) {
      columns.clear();
      for (uint32_t c : set) { // if nobody has loaded it, nobody compares it with anything
        if (!tables[r.table].has(c)) break;
        const ColumnSchema& s = table.schema().columns[c];
        add(c, s.type, s.nullable, s.base + static_cast<int64_t>(s.min), s.base + static_cast<int64_t>(s.max));
      }
      if (columns.size() == set.size()) f(columns);
    }
    return;
  }
  const Block& b = *r.block;
  const auto addAll = [&](const Exs& keys) {
    columns.clear();
    for (const Ex* k : keys) {
      const auto it = std::ranges::find(b.select, k);
      if (it == b.select.end()) return;
      add(static_cast<uint32_t>(it - b.select.begin()), k->type, k->nullable, k->lo, k->hi);
    }
    f(columns);
  };
  if (b.groups) addAll(b.keys);
  if (!b.unique.empty()) addAll(b.unique);
  if (b.distinct) addAll(b.select);
}

bool isMadeOf(std::span<const Ex* const> keys, const Ex* e) {
  if (!(e->uses || e->aggregates) || std::ranges::contains(keys, e)) return true;
  if (e->kind == Ex::Kind::Column || e->kind == Ex::Kind::Aggregate) return false;
  return (!e->a || isMadeOf(keys, e->a)) && (!e->b || isMadeOf(keys, e->b)) && (!e->c || isMadeOf(keys, e->c));
}

uint64_t Query::determinedBy(const Block& block, std::span<const Ex* const> keys) {
  uint64_t known = 0;
  const auto isKnown = [&](const Ex* e) { return !(e->uses & ~known) || isMadeOf(keys, e); };
  const auto equalsKnown = [&](const Ex* e) {
    return isKnown(e) || std::ranges::any_of(block.where, [&](const Ex* c) { return isEquality(c) && ((c->a == e && isKnown(c->b)) || (c->b == e && isKnown(c->a))); });
  };
  for (bool again = true; std::exchange(again, false);)
    for (const Relation* r : block.relations) {
      if (r->join != Join::Inner || known & r->bit()) continue;
      forEachUnique(*r, [&](std::span<const Ex* const> columns) {
        if (known & r->bit() || !std::ranges::all_of(columns, equalsKnown)) return;
        known |= r->bit();
        again = true;
      });
    }
  return known;
}

Exs Query::neededKeys(const Block& block) {
  Exs keys(block.groupBy, arena);
  if (keys.size() < 2) return keys;
  for (const bool canBe : {false, true}) // the widest ones go first
    for (size_t i = keys.size(); i-- > 0;) {
      if (canBeKey(keys[i]) != canBe || keys.size() == 1) continue;
      Exs others(keys, arena);
      others.erase(others.begin() + static_cast<std::ptrdiff_t>(i));
      if (isMadeOf(others, keys[i]) || !(keys[i]->uses & ~determinedBy(block, others))) keys = std::move(others);
    }
  return keys;
}

} // namespace umb::sql

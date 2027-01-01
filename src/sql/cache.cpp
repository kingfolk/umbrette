#include "sql/cache.h"

#include <array>
#include <memory_resource>
#include <vector>

namespace umb::sql {

/// Everything that the code depends on, apart from the tables.
void QueryCache::appendKey(std::pmr::string& key, std::string_view text, const Options& options) {
  // A new option does not compile here before it has a place in the key.
  const auto& [planner, strategy, explanation, constants, expected, hideLiterals, headroom] = options;
  const auto& [searchOrder, mostPairs, deriveEqualities, direct, lateFilters, arrays, shared, own, partition, fuse, orderToFuse, lookUpGroups, restrictGroups, restrictEarly, groupEarly, shareReads, workers, notes] = planner;
  for (const bool b : {searchOrder, deriveEqualities, arrays, fuse, lookUpGroups, groupEarly, shareReads, hideLiterals, headroom, constants != nullptr}) key += b ? '1' : '0';
  for (const Use u : {direct, lateFilters, shared, own, partition, orderToFuse, restrictGroups, restrictEarly}) key += static_cast<char>('0' + static_cast<int>(u));
  key += strategy ? static_cast<char>('0' + static_cast<int>(*strategy)) : '-';
  const auto add = [&](const auto& number) { key.append(reinterpret_cast<const char*>(&number), sizeof number); };
  add(workers), add(mostPairs);
  if (constants) {
    add(constants->size());
    for (const Argument& a : *constants) {
      // 1, 1.0, true and '1' are not the same.
      const std::string value = toString(a);
      const auto* number = std::get_if<Argument::Number>(&a.value());
      add(a.value().index()), add(number ? number->scale : 0u), add(value.size());
      key += value;
    }
  }
  key += text;
}

std::shared_ptr<const CompiledSql> QueryCache::get(Compiler& compiler, std::string_view text, const Options& options, Outcome* outcome) {
  std::array<std::byte, 4096> buffer;
  std::pmr::monotonic_buffer_resource arena(buffer.data(), buffer.size());
  std::pmr::string key(&arena);
  key.reserve(text.size() + 64);
  appendKey(key, text, options);

  const uint64_t changes = catalog_.changes(); // before anybody looks at the tables
  std::shared_ptr<const CompiledSql> query;
  {
    const std::scoped_lock lock(mutex_);
    if (const auto known = byKey_.find(key); known != byKey_.end()) {
      entries_.splice(entries_.begin(), entries_, known->second);
      query = known->second->query;
      if (known->second->changes == changes) {
        ++statistics_.hits;
        if (outcome) *outcome = Outcome::Hit;
        return query;
      }
    }
  }

  // All that takes time happens without the lock. Several threads can do the same, and then the last one counts.
  Outcome what = Outcome::Miss;
  if (query) {
    what = Outcome::Hit;
    if (!query->isCurrent(catalog_)) {
      query = query->withTablesOf(catalog_);
      what = query ? Outcome::Rebound : Outcome::Stale;
    }
    if (!query) { // whatever happens next, nobody needs it any more
      const std::scoped_lock lock(mutex_);
      if (const auto known = byKey_.find(key); known != byKey_.end() && known->second->changes != changes) drop(known->second);
    }
  }
  if (!query) {
    Options own = options;
    own.headroom = true;
    query = std::make_shared<CompiledSql>(compiler, catalog_, text, own);
  }

  const std::scoped_lock lock(mutex_);
  ++(what == Outcome::Hit ? statistics_.hits : what == Outcome::Rebound ? statistics_.rebound : what == Outcome::Miss ? statistics_.misses : statistics_.stale);
  if (outcome) *outcome = what;
  if (const auto known = byKey_.find(key); known != byKey_.end()) {
    if (known->second->changes > changes) return query; // somebody else has seen newer tables
    drop(known->second);
  }
  entries_.push_front({std::string(key), query, changes});
  byKey_.emplace(entries_.front().key, entries_.begin());
  ++statistics_.queries, statistics_.codeBytes += query->plan().codeBytes();
  shrink();
  return query;
}

void QueryCache::drop(Entries::iterator entry) {
  --statistics_.queries, statistics_.codeBytes -= entry->query->plan().codeBytes();
  byKey_.erase(entry->key);
  entries_.erase(entry);
}
void QueryCache::shrink() {
  while (!entries_.empty() && (statistics_.queries > limits_.queries || statistics_.codeBytes > limits_.codeBytes)) {
    drop(std::prev(entries_.end()));
    ++statistics_.evictions;
  }
}

void QueryCache::refresh() {
  const uint64_t changes = catalog_.changes();
  std::vector<std::pair<std::string, std::shared_ptr<const CompiledSql>>> old;
  {
    const std::scoped_lock lock(mutex_);
    for (const Entry& e : entries_)
      if (e.changes != changes) old.emplace_back(e.key, e.query);
  }
  for (auto& [key, query] : old) {
    const auto now = query->isCurrent(catalog_) ? query : query->withTablesOf(catalog_);
    const std::scoped_lock lock(mutex_);
    const auto known = byKey_.find(key);
    if (known == byKey_.end() || known->second->query != query) continue; // somebody was faster
    if (now) known->second->query = now, known->second->changes = changes;
    else drop(known->second);
  }
}
void QueryCache::clear() {
  const std::scoped_lock lock(mutex_);
  byKey_.clear(), entries_.clear();
  statistics_.queries = 0, statistics_.codeBytes = 0;
}
QueryCache::Statistics QueryCache::statistics() const {
  const std::scoped_lock lock(mutex_);
  return statistics_;
}

} // namespace umb::sql

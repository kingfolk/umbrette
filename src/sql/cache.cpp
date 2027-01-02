#include "sql/cache.h"

#include <algorithm>
#include <array>
#include <limits>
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

double QueryCache::distance(std::span<const double> expected, const CompiledSql& query) {
  const auto& mine = query.expectedShares();
  if (mine.size() != expected.size()) return std::numeric_limits<double>::infinity(); // it is for any values
  double far = 1;
  for (size_t i = 0; i < expected.size(); ++i) {
    const double a = std::max(expected[i], kFewest), b = std::max(mine[i], kFewest);
    far = std::max(far, a > b ? a / b : b / a);
  }
  return far;
}

/// The plan that has this query, or the first one.
QueryCache::Plan* QueryCache::find(std::string_view key, const CompiledSql* query) {
  const auto known = byKey_.find(key);
  if (known == byKey_.end()) return nullptr;
  auto& plans = known->second->plans;
  const auto plan = query ? std::ranges::find(plans, query, [](const Plan& p) { return p.query.get(); }) : plans.begin();
  return plan == plans.end() ? nullptr : &*plan;
}

std::shared_ptr<const CompiledSql> QueryCache::get(Compiler& compiler, std::string_view text, const Options& options, Outcome* outcome) {
  std::array<std::byte, 4096> buffer;
  std::pmr::monotonic_buffer_resource arena(buffer.data(), buffer.size());
  std::pmr::string key(&arena);
  key.reserve(text.size() + 64);
  appendKey(key, text, options);

  const uint64_t changes = catalog_.changes(); // before anybody looks at the tables
  Outcome what = Outcome::Miss;
  Query query;
  /// The values choose one of several plans. Any of these can tell how many rows they let pass, and that takes no lock.
  std::vector<double> shares;
  if (options.expected) {
    {
      const std::scoped_lock lock(mutex_);
      if (const Plan* const plan = find(key, nullptr)) query = plan->query;
    }
    if (query) shares = query->sharesFor(*options.expected);
  }
  {
    const std::scoped_lock lock(mutex_);
    query = nullptr;
    if (const auto known = byKey_.find(key); known != byKey_.end()) {
      entries_.splice(entries_.begin(), entries_, known->second);
      auto& plans = known->second->plans;
      auto best = plans.begin();
      if (!shares.empty()) {
        std::array<double, kPlans> far;
        std::ranges::transform(plans, far.begin(), [&](const Plan& p) { return distance(shares, *p.query); });
        const auto nearest = std::min_element(far.begin(), far.begin() + static_cast<ptrdiff_t>(plans.size())) - far.begin();
        best += nearest;
        if (far[static_cast<size_t>(nearest)] > kFar && plans.size() < kPlans) best = plans.end(), what = Outcome::Other;
      }
      if (best != plans.end()) {
        std::rotate(plans.begin(), best, best + 1);
        query = plans[0].query;
        if (plans[0].changes == changes) {
          ++statistics_.hits;
          if (outcome) *outcome = Outcome::Hit;
          return query;
        }
      }
    }
  }

  // All that takes time happens without the lock. Several threads can do the same, and then the last one counts.
  const Query before = query;
  if (query) {
    what = Outcome::Hit;
    if (!query->isCurrent(catalog_)) {
      query = query->withTablesOf(catalog_);
      what = query ? Outcome::Rebound : Outcome::Stale;
    }
    if (!query) { // whatever happens next, nobody needs it any more
      const std::scoped_lock lock(mutex_);
      if (const Plan* const plan = find(key, before.get()); plan && plan->changes != changes) drop(key, before.get());
    }
  }
  if (!query) {
    Options own = options;
    own.headroom = true;
    query = std::make_shared<CompiledSql>(compiler, catalog_, text, own);
  }

  const std::scoped_lock lock(mutex_);
  ++(what == Outcome::Hit ? statistics_.hits : what == Outcome::Rebound ? statistics_.rebound : what == Outcome::Miss ? statistics_.misses : what == Outcome::Stale ? statistics_.stale : statistics_.others);
  if (outcome) *outcome = what;
  auto known = byKey_.find(key);
  if (known != byKey_.end()) {
    // Another thread can have made one for these values, or have put this one on newer tables.
    auto& plans = known->second->plans;
    const auto same = std::ranges::find_if(plans, [&](const Plan& p) { return p.query == before || distance(query->expectedShares(), *p.query) == 1; });
    if (same != plans.end()) {
      if (same->changes > changes) return query;
      statistics_.codeBytes += query->plan().codeBytes() - same->query->plan().codeBytes();
      *same = {query, changes};
      std::rotate(plans.begin(), same, same + 1);
      shrink();
      return query;
    }
    if (plans.size() == kPlans) drop(key, plans.back().query.get());
  } else {
    entries_.push_front({std::string(key), {}});
    known = byKey_.emplace(entries_.front().key, entries_.begin()).first;
  }
  auto& plans = known->second->plans;
  plans.insert(plans.begin(), {query, changes});
  ++statistics_.queries, statistics_.codeBytes += query->plan().codeBytes();
  shrink();
  return query;
}

/// Also the entry, if this was the only plan.
void QueryCache::drop(std::string_view key, const CompiledSql* query) {
  const auto entry = byKey_.find(key)->second;
  --statistics_.queries, statistics_.codeBytes -= query->plan().codeBytes();
  std::erase_if(entry->plans, [&](const Plan& p) { return p.query.get() == query; });
  if (!entry->plans.empty()) return;
  byKey_.erase(entry->key);
  entries_.erase(entry);
}
void QueryCache::shrink() {
  while (!entries_.empty() && (statistics_.queries > limits_.queries || statistics_.codeBytes > limits_.codeBytes)) {
    drop(entries_.back().key, entries_.back().plans.back().query.get());
    ++statistics_.evictions;
  }
}

void QueryCache::refresh() {
  const uint64_t changes = catalog_.changes();
  std::vector<std::pair<std::string, Query>> old;
  {
    const std::scoped_lock lock(mutex_);
    for (const Entry& e : entries_)
      for (const Plan& p : e.plans)
        if (p.changes != changes) old.emplace_back(e.key, p.query);
  }
  for (auto& [key, query] : old) {
    const auto now = query->isCurrent(catalog_) ? query : query->withTablesOf(catalog_);
    const std::scoped_lock lock(mutex_);
    Plan* const plan = find(key, query.get());
    if (!plan) continue; // somebody was faster
    if (now) *plan = {now, changes};
    else drop(key, query.get());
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

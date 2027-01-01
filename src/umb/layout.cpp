#include "umb/layout.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <new>
#include <stdexcept>

#include "umb/ir.h"

namespace umb {

using ir::CompileError;

Layout::Layout(std::pmr::memory_resource* memory) : fields_(memory) {
  static std::atomic<uint64_t> last = 0;
  number_ = last.fetch_add(1, std::memory_order_relaxed) + 1;
  fields_.reserve(8);
}

uint32_t Layout::append(uint64_t bytes, uint32_t alignment, const Aggregation* kind) {
  if (frozen_) throw CompileError("the layout is frozen");
  if (!std::has_single_bit(alignment)) throw CompileError("an alignment has to be a power of two");
  const uint64_t offset = (uint64_t{bytes_} + alignment - 1) & -uint64_t{alignment};
  constexpr uint64_t kMaxBytes = INT32_MAX; // generated code has offsets with a sign
  if (bytes > kMaxBytes || offset > kMaxBytes - bytes) throw CompileError("the layout is too large");
  bytes_ = static_cast<uint32_t>(offset + bytes);
  alignment_ = std::max(alignment_, alignment);
  fields_.push_back({static_cast<uint32_t>(offset), kind});
  return static_cast<uint32_t>(fields_.size() - 1);
}

void Layout::freeze(uint32_t alignment) {
  if (frozen_) throw CompileError("the layout is frozen");
  if (!std::has_single_bit(alignment)) throw CompileError("an alignment has to be a power of two");
  alignment_ = std::max(alignment_, alignment);
  const uint64_t stride = (uint64_t{bytes_} + alignment_ - 1) & -uint64_t{alignment_};
  if (stride > INT32_MAX) throw CompileError("the layout is too large");
  bytes_ = static_cast<uint32_t>(stride);
  frozen_ = true;
}

uint32_t Layout::stride() const {
  if (!frozen_) throw CompileError("the layout is not frozen yet");
  return bytes_;
}

uint32_t Layout::alignment() const {
  if (!frozen_) throw CompileError("the layout is not frozen yet");
  return alignment_;
}

void Layout::check(const Handle& handle) const {
  if (handle.layout_ != number_) throw CompileError("the field or slot belongs to another layout");
  if (!frozen_) throw CompileError("the layout is not frozen yet");
}

uint32_t Layout::offsetOf(const Handle& field) const {
  check(field);
  return fields_[field.index_].offset;
}

GroupsSlot StateLayout::groups(Layout group, uint64_t count) {
  if (!group.frozen_) group.freeze();
  if (group.fields_.empty() || count == 0) throw CompileError("there are no groups or nothing in them");
  // Workers have groups of their own, and nobody would merge a plain field.
  if (std::ranges::any_of(group.fields_, [](const Layout::Entry& f) { return !f.kind; })) throw CompileError("groups can only hold aggregates");
  if (count > INT32_MAX / group.stride()) throw CompileError("the layout is too large");
  const uint32_t slot = slots_.append(count * group.stride(), group.alignment());
  groups_.push_back({slots_.fields_[slot].offset, static_cast<uint32_t>(count), std::move(group)});
  return slots_.handle<GroupsSlot>(static_cast<uint32_t>(groups_.size() - 1));
}

uint32_t StateLayout::addTable(Layout entry, uint8_t keyBytes) {
  if (!entry.frozen_) entry.freeze();
  // Generated code clears new entries, and nobody visits them before the memory is given back.
  if (std::ranges::any_of(entry.fields_, [](const Layout::Entry& f) { return f.kind && (f.kind->initialize || f.kind->destroy); }))
    throw CompileError("aggregates in a hash table have to start as zero and own nothing");
  const uint32_t slot = slots_.append(sizeof(HashTableBase), alignof(HashTableBase));
  tables_.push_back({slots_.fields_[slot].offset, keyBytes, std::move(entry)});
  return static_cast<uint32_t>(tables_.size() - 1);
}

RowsSlot StateLayout::addRows(Layout row) {
  if (!row.frozen_) row.freeze(alignof(uint64_t));
  const uint32_t slot = slots_.append(sizeof(RowStore), alignof(RowStore));
  rows_.push_back({slots_.fields_[slot].offset, std::move(row)});
  return slots_.handle<RowsSlot>(static_cast<uint32_t>(rows_.size() - 1));
}

DenseSlot StateLayout::addDense(Layout entry, uint64_t count) {
  if (!entry.frozen_) entry.freeze();
  if (std::ranges::any_of(entry.fields_, [](const Layout::Entry& f) { return f.kind && (f.kind->initialize || f.kind->destroy); }))
    throw CompileError("aggregates in a table have to start as zero and own nothing");
  const uint32_t slot = slots_.append(sizeof(DenseTableBase), alignof(DenseTableBase));
  dense_.push_back({slots_.fields_[slot].offset, count, std::move(entry)});
  return slots_.handle<DenseSlot>(static_cast<uint32_t>(dense_.size() - 1));
}

const StateLayout::Dense& StateLayout::operator[](DenseSlot slot) const {
  slots_.check(slot);
  return dense_[slot.index_];
}

const StateLayout::Rows& StateLayout::operator[](RowsSlot slot) const {
  slots_.check(slot);
  return rows_[slot.index_];
}

const StateLayout::Groups& StateLayout::operator[](GroupsSlot slot) const {
  slots_.check(slot);
  return groups_[slot.index_];
}

const StateLayout::Table& StateLayout::table(const Handle& slot) const {
  slots_.check(slot);
  return tables_[slot.index_];
}

/// Calls f(kind, memory, cells) for the aggregates of the state.
template <class F>
void QueryState::forEachAggregate(F&& f) const {
  for (const Layout::Entry& e : layout_.slots_.fields_)
    if (e.kind) f(*e.kind, memory_ + e.offset, Cells{sizeof(uint64_t), 0, 1});
  for (const StateLayout::Groups& g : layout_.groups_)
    for (const Layout::Entry& e : g.group.fields_) f(*e.kind, memory_ + g.offset + e.offset, Cells{sizeof(uint64_t), g.group.stride(), g.count});
}

QueryState::QueryState(const StateLayout& layout)
    : layout_(layout), memory_(static_cast<std::byte*>(::operator new(layout.bytes(), std::align_val_t{kCacheLine}))) {
  static_assert(std::is_nothrow_default_constructible_v<HashTableBase>); // else what was made before would have to go
  std::memset(memory_, 0, layout.bytes());
  forEachAggregate([](const Aggregation& kind, std::byte* at, const Cells& cells) {
    if (kind.initialize) kind.initialize(at, cells);
  });
  for (const StateLayout::Table& t : layout.tables_) {
    auto& table = *new (memory_ + t.offset) HashTableBase;
    table.wide = t.keyBytes == sizeof(uint64_t);
    table.keepsAll = t.repeated == Repeated::Stays;
    if (t.repeated == Repeated::IsDropped) table.merge = [](EntryHeader&, const EntryHeader&) {};
  }
  static_assert(std::is_nothrow_default_constructible_v<RowStore>);
  for (const StateLayout::Rows& r : layout.rows_) new (memory_ + r.offset) RowStore;
  static_assert(std::is_nothrow_default_constructible_v<DenseTableBase>);
  for (const StateLayout::Dense& d : layout.dense_) new (memory_ + d.offset) DenseTableBase;
}

QueryState::~QueryState() {
  for (const StateLayout::Table& t : layout_.tables_) std::destroy_at(reinterpret_cast<HashTableBase*>(memory_ + t.offset));
  for (const StateLayout::Rows& r : layout_.rows_) std::destroy_at(reinterpret_cast<RowStore*>(memory_ + r.offset));
  for (const StateLayout::Dense& d : layout_.dense_) std::destroy_at(reinterpret_cast<DenseTableBase*>(memory_ + d.offset));
  forEachAggregate([](const Aggregation& kind, std::byte* at, const Cells& cells) {
    if (kind.destroy) kind.destroy(at, cells);
  });
  ::operator delete(memory_, std::align_val_t{kCacheLine});
}

const std::byte* QueryState::group(GroupsSlot slot, uint32_t i) const {
  const StateLayout::Groups& g = layout_[slot];
  if (i >= g.count) throw std::out_of_range("there are not so many groups");
  return memory_ + g.offset + size_t{i} * g.group.stride();
}

} // namespace umb

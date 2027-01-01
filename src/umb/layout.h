#pragma once
// Layouts that are computed while a query is compiled. They take the place of the C++ structs that handwritten
// plans declare for their state and for the entries of tables.
//
//   Layout       the fields of a table entry or of a group
//   StateLayout  the slots of a query: tables, arrays of groups and single aggregates
//   QueryState   the memory of one execution, which owns what is in the slots
//
// Fields are only ever added, each behind the last one, until the layout is frozen. After that they can be used. A
// handle such as Field knows which layout made it, but no offset: the layout resolves it, and fails if the handle
// belongs to another one. This happens while compiling or before a loop, never for each row.
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <memory_resource>
#include <type_traits>
#include <utility>
#include <vector>

#include "umb/aggregate.h"
#include "umb/dense_table.h"
#include "umb/hash_table.h"
#include "umb/row_store.h"
#include "umb/types.h"

namespace umb {

/// What a pipeline does with the entries of a table.
enum class Access : uint8_t {
  Read,   // entries that other workers read, too
  Update, // and add to. Aggregates change by atomic instructions
  Write,  // a new entry or a group of the worker, which nobody else knows
};

/// An aggregate function with a state of 64 bits. Generated code updates it with an Input through a Ref.
template <class A>
concept Aggregate = requires(uint64_t state) {
  typename A::Input;
  { A::kKind } -> std::convertible_to<const Aggregation&>; // the steps that the runtime takes
  A::finalize(state);                                      // the result
};

/// Zero if there are no rows. Whether there are any is for the plan to find out, usually with CountRows.
template <class L>
struct Sum {
  using Input = L;
  static constexpr const Aggregation& kKind = kAddition;
  static constexpr L finalize(uint64_t state) { return fromRaw<L>(state); }
};
using CountRows = Sum<Count>;

/// What all handles have in common.
class Handle {
  friend class Layout;
  friend class StateLayout;
  uint64_t layout_ = 0; // the number of the layout that made it; none has this one
  uint32_t index_ = 0;

public:
  bool operator==(const Handle&) const = default;
};
/// A field that keeps an L as an N.
template <class L, class N>
class Field : public Handle {};
/// A field with the state of an aggregate.
template <Aggregate A>
class AggregateField : public Handle {};

/// Reads a field of an entry in memory.
template <class L, class N>
struct FieldReader {
  uint32_t offset;
  L operator()(const std::byte* entry) const {
    N raw;
    std::memcpy(&raw, entry + offset, sizeof raw);
    return fromRaw<L>(raw);
  }
};
/// Reads the result of an aggregate.
template <Aggregate A>
struct AggregateReader {
  uint32_t offset;
  auto operator()(const std::byte* entry) const {
    uint64_t state;
    std::memcpy(&state, entry + offset, sizeof state);
    return A::finalize(state);
  }
};

class Layout {
public:
  explicit Layout(std::pmr::memory_resource* memory = std::pmr::get_default_resource());
  /// Handles stay with the fields. There are no copies, because two layouts would have the same number.
  Layout(Layout&& o) noexcept
      : number_(std::exchange(o.number_, UINT64_MAX)), bytes_(o.bytes_), alignment_(o.alignment_),
        frozen_(std::exchange(o.frozen_, true)), fields_(std::move(o.fields_)) {}

  /// A smaller alignment than usual packs the entries. Generated code can read and write such a field, but an update
  /// by an atomic instruction does not compile.
  template <class L, class N = uint64_t>
  Field<L, N> field(uint32_t alignment = alignof(N)) {
    static_assert(std::is_unsigned_v<N>);
    return handle<Field<L, N>>(append(sizeof(N), alignment));
  }
  template <Aggregate A>
  AggregateField<A> aggregate(uint32_t alignment = alignof(uint64_t)) {
    return handle<AggregateField<A>>(append(sizeof(uint64_t), alignment, &A::kKind));
  }

  /// The same for types that are data.
  Handle addField(uint32_t bytes, uint32_t alignment) { return handle<Handle>(append(bytes, alignment)); }
  Handle addAggregate(const Aggregation& kind, uint32_t bytes = sizeof(uint64_t)) { return handle<Handle>(append(bytes, alignof(uint64_t), &kind)); }
  /// Without what the alignment adds at the end.
  uint32_t bytesSoFar() const { return bytes_; }

  /// Ends the list of fields. Entries then follow each other at a distance that is a multiple of their alignment,
  /// which is that of the fields or the given one if that is larger.
  void freeze(uint32_t alignment = 1);

  // These need a frozen layout.
  uint32_t stride() const;
  uint32_t alignment() const;
  uint32_t offsetOf(const Handle& field) const;
  template <class L, class N>
  FieldReader<L, N> reader(Field<L, N> field) const { return {offsetOf(field)}; }
  template <class A>
  AggregateReader<A> reader(AggregateField<A> field) const { return {offsetOf(field)}; }

private:
  friend class StateLayout;
  friend class QueryState;
  struct Entry {
    uint32_t offset;
    const Aggregation* kind; // null if the field is not an aggregate
  };
  uint32_t append(uint64_t bytes, uint32_t alignment, const Aggregation* kind = nullptr);
  template <class H>
  H handle(uint32_t index) const {
    H h;
    h.layout_ = number_;
    h.index_ = index;
    return h;
  }
  void check(const Handle& handle) const;

  uint64_t number_;
  uint32_t bytes_ = 0, alignment_ = 1;
  bool frozen_ = false;
  std::pmr::vector<Entry> fields_;
};

/// Entries of a hash table with keys K, which are kept as N. They begin with an EntryHeader or a WideHeader.
template <class K, class N = uint32_t>
class HashEntryLayout : public Layout {
  static_assert(std::is_same_v<N, uint32_t> || std::is_same_v<N, uint64_t>);

public:
  HashEntryLayout() {
    field<Chain>(alignof(EntryHeader));
    key = field<K, N>(alignof(EntryHeader));
  }
  Field<K, N> key;

private:
  struct Chain { uint64_t raw; }; // the link to the next entry, which belongs to the runtime
};

/// An array with a group for every combination of keys.
class GroupsSlot : public Handle {};
/// K is void if the type of the keys is data.
template <class K>
class HashTableSlot : public Handle {};

/// Rows that a pipeline appends, or groups.
class RowsSlot : public Handle {};
/// A table with an entry for every key.
class DenseSlot : public Handle {};
/// What a hash table does with another entry that has the same key.
enum class Repeated : uint8_t { Fails, Stays, IsDropped };

class StateLayout {
public:
  struct Groups {
    uint32_t offset, count;
    Layout group;
  };
  struct Table {
    uint32_t offset;
    uint8_t keyBytes;
    Layout entry;
    Repeated repeated = Repeated::Fails;
  };
  struct Rows {
    uint32_t offset;
    Layout row;
  };
  struct Dense {
    uint32_t offset;
    uint64_t count; // of entries, at most
    Layout entry;
  };

  explicit StateLayout(std::pmr::memory_resource* memory = std::pmr::get_default_resource())
      : slots_(memory), groups_(memory), tables_(memory), rows_(memory), dense_(memory) {}

  template <Aggregate A>
  AggregateField<A> aggregate() { return slots_.aggregate<A>(); }
  /// The groups can hold nothing but aggregates.
  GroupsSlot groups(Layout group, uint64_t count);
  template <class K, class N>
  HashTableSlot<K> hashTable(HashEntryLayout<K, N> entry) { return slots_.handle<HashTableSlot<K>>(addTable(std::move(entry), sizeof(N))); }

  /// The same for types that are data. The entry has to begin like an EntryHeader or a WideHeader.
  Handle addAggregate(const Aggregation& kind, uint32_t bytes = sizeof(uint64_t)) { return slots_.addAggregate(kind, bytes); }
  /// Memory for the plan itself, which starts as zero.
  Handle addBlock(uint32_t bytes) { return slots_.addField(bytes, alignof(uint64_t)); }
  HashTableSlot<void> addHashTable(Layout entry, uint8_t keyBytes, Repeated repeated = Repeated::Fails) {
    const uint32_t table = addTable(std::move(entry), keyBytes);
    tables_[table].repeated = repeated;
    return slots_.handle<HashTableSlot<void>>(table);
  }
  /// A row with groups has to begin like kGroupKeysAt says.
  RowsSlot addRows(Layout row);
  /// Somebody has to reserve the table in each state.
  DenseSlot addDense(Layout entry, uint64_t count);

  void freeze() { slots_.freeze(kCacheLine); }

  // These need a frozen layout.
  uint32_t bytes() const { return slots_.stride(); }
  /// Of a single aggregate.
  uint32_t offsetOf(const Handle& slot) const { return slots_.offsetOf(slot); }
  const Groups& operator[](GroupsSlot slot) const;
  template <class K>
  const Table& operator[](HashTableSlot<K> slot) const { return table(slot); }
  const Rows& operator[](RowsSlot slot) const;
  const Dense& operator[](DenseSlot slot) const;

private:
  friend class QueryState;
  uint32_t addTable(Layout entry, uint8_t keyBytes);
  const Table& table(const Handle& slot) const;

  Layout slots_;
  std::pmr::vector<Groups> groups_;
  std::pmr::vector<Table> tables_;
  std::pmr::vector<Rows> rows_;
  std::pmr::vector<Dense> dense_;
};

/// What one execution owns: the tables and the final aggregates. The layout has to outlive it.
class QueryState {
public:
  explicit QueryState(const StateLayout& layout);
  ~QueryState();
  QueryState(const QueryState&) = delete;

  /// The result of an aggregate.
  template <class A>
  auto operator[](AggregateField<A> slot) const { return AggregateReader<A>{layout_.offsetOf(slot)}(memory_); }
  /// Group number i. Their fields are read with a reader of their layout.
  const std::byte* group(GroupsSlot slot, uint32_t i) const;
  template <class K>
  const HashTableBase& operator[](HashTableSlot<K> slot) const {
    return *reinterpret_cast<const HashTableBase*>(memory_ + layout_[slot].offset);
  }

  /// Gives the memory of the table back when no pipeline needs it any more.
  void release(HashTableSlot<void> slot) { reinterpret_cast<HashTableBase*>(memory_ + layout_[slot].offset)->release(); }
  RowStore& operator[](RowsSlot slot) { return *reinterpret_cast<RowStore*>(memory_ + layout_[slot].offset); }
  DenseTableBase& operator[](DenseSlot slot) { return *reinterpret_cast<DenseTableBase*>(memory_ + layout_[slot].offset); }

  const StateLayout& layout() const { return layout_; }
  std::byte* memory() { return memory_; }

private:
  template <class F>
  void forEachAggregate(F&& f) const;

  const StateLayout& layout_;
  std::byte* const memory_;
};

} // namespace umb

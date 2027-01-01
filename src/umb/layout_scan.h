#pragma once
// The plan API for computed layouts. It is the same as that of Scan for a struct, except that handles take the
// place of pointers to members, and that there are three kinds of access to an entry.
#include "umb/codegen.h"
#include "umb/layout.h"

namespace umb {

enum class Access : uint8_t {
  Read,   // entries that other workers read, too
  Update, // and add to. Aggregates change by atomic instructions
  Write,  // a new entry or a group of the worker, which nobody else knows
};

/// An entry of a table or a group, chosen by the current row.
template <Access A>
class EntryRef {
public:
  EntryRef(ir::Function* fn, ir::ValueId address, const Layout& layout) : fn_(fn), address_(address), layout_(&layout) {}

  template <class L, class N>
  Val<L> get(Field<L, N> field) const { return loadField<L, N>(fn_, address_, layout_->offsetOf(field)); }
  template <class L, class N>
    requires(A == Access::Write)
  void set(Field<L, N> field, Val<L> v) const { storeField<L, N>(fn_, address_, layout_->offsetOf(field), v); }
  template <class L, class N>
    requires(A == Access::Write)
  void set(Field<L, N> field, L v) const { set(field, Val<L>(fn_, fn_->constant(v.raw))); }
  template <Aggregate F>
    requires(A != Access::Read)
  Ref<typename F::Input> operator[](AggregateField<F> field) const { return {fn_, address_, layout_->offsetOf(field), F::kKind}; }

private:
  ir::Function* fn_;
  ir::ValueId address_;
  const Layout* layout_;
};

/// Builds the body of `for each row of Table: ...`, accumulating into the slots of a layout.
template <class Table>
class Scan<Table, QueryState> : public TableScan<Table> {
  using TableScan<Table>::fn_;

public:
  Scan(ir::Function* fn, const StateLayout& layout) : TableScan<Table>(fn), layout_(&layout) {}

  using TableScan<Table>::operator[];
  /// An aggregate of its own, not part of a group.
  template <Aggregate F>
  Ref<typename F::Input> operator[](AggregateField<F> slot) const { return {fn_, {ir::kFrame}, layout_->offsetOf(slot), F::kKind}; }

  /// Adds an entry for the current row. Its other fields start as zero.
  template <class K>
  EntryRef<Access::Write> insert(HashTableSlot<K> slot, Val<K> key) const {
    const StateLayout::Table& table = (*layout_)[slot];
    const ir::ValueId entry = fn_->insert(table.offset, table.entry.stride(), table.keyBytes);
    fn_->store(entry, offsetof(EntryHeader, key), table.keyBytes, key.id());
    return {fn_, entry, table.entry};
  }

  /// The entry with this key. Rows without one skip the rest of the pipeline.
  template <class K>
  EntryRef<Access::Read> lookup(HashTableSlot<K> slot, Val<K> key) const { return find<Access::Read>(slot, key); }
  /// The same, to add to its aggregates.
  template <class K>
  EntryRef<Access::Update> update(HashTableSlot<K> slot, Val<K> key) const { return find<Access::Update>(slot, key); }

  /// The current row's group, as for a Scan with a struct.
  template <class First, class... Rest>
  EntryRef<Access::Write> groupBy(GroupsSlot slot, Val<First> first, Val<Rest>... rest) const {
    const StateLayout::Groups& groups = (*layout_)[slot];
    return {fn_, fn_->element(this->groupIndex(first, rest...), groups.offset, groups.group.stride(), groups.count), groups.group};
  }

private:
  template <Access A, class K>
  EntryRef<A> find(HashTableSlot<K> slot, Val<K> key) const {
    const StateLayout::Table& table = (*layout_)[slot];
    return {fn_, fn_->lookup(table.offset, table.entry.stride(), key.id(), table.keyBytes), table.entry};
  }

  const StateLayout* layout_;
};

inline std::byte* memoryOf(QueryState& state) { return state.memory(); }

} // namespace umb

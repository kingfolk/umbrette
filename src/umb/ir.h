#pragma once
// Expression IR of one pipeline: a flat array of 16-byte instructions in SSA form.
//
// There is no control flow graph. The loop over the morsel is implicit, and a Filter leaves the
// current iteration, so each instruction is dominated by everything before it.
//
// Every value carries the range it can take. This one mechanism does three jobs: a range that is a
// single point is a constant, a predicate whose outcome the range decides folds away, and a sum
// whose worst case fits 64 bits needs no overflow check.
#include <cstdint>
#include <memory_resource>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

namespace umb::ir {

struct CompileError : std::runtime_error {
  using std::runtime_error::runtime_error;
};

struct Range {
  uint64_t lo, hi; // inclusive; empty if lo > hi
  bool isPoint() const { return lo == hi; }
  bool isEmpty() const { return lo > hi; }
  bool operator==(const Range&) const = default;
};

enum class Op : uint8_t {
  Const,   // value is range.lo
  Load,    // a = column index; 8 bytes: the word of a 16-byte string at `offset`
  InRange, // a = value, b = index into intervals()
  Add,     // a, b = values; a constant is always b
  Sub,     // a, b = values
  Mul,     // a, b = values
  Element, // address of element a of an array in the state: state + (int32_t)b + a * offset
  // Roots: instructions with an effect.
  Filter, // a = first operand in operands(), b = operand count
  Lookup, // address of the entry with key a in the hash table at state + b; skips the row if there is none
  Insert, // address of a new entry of `offset` bytes in the hash table at state + b
  Store,  // a = value, b = address, offset = field, bytes = its size
  Sum,    // a = value, b = address or kState, offset = field
  Count,  // b = address or kState, offset = field
};

struct ValueId {
  uint32_t index;
  bool operator==(const ValueId&) const = default;
};

/// A hash table that the pipeline uses.
struct Table {
  uint32_t stateOffset;
  uint32_t entryBytes; // of new entries, 0 if the pipeline only looks up
};

/// Accumulator target: a field of the state itself, kept in a register during the loop.
inline constexpr uint32_t kState = UINT32_MAX;

struct Inst {
  Op op;
  uint8_t bytes = 0;        // Load, Store: element size
  uint16_t checked : 1 = 0; // Sum: the total may exceed 64 bits
  uint16_t offset : 15 = 0;
  uint32_t a = 0, b = 0;
  uint32_t uses = 0; // filled in by countUses()
};
static_assert(sizeof(Inst) == 16);

class Function {
public:
  /// `maxRows` bounds how many rows one state will ever see, over all morsels.
  Function(std::pmr::memory_resource* arena, uint64_t maxRows)
      : maxRows_(maxRows), insts_(arena), ranges_(arena), intervals_(arena), operands_(arena), tables_(arena) {}

  ValueId constant(uint64_t v);
  ValueId load(uint32_t column, uint8_t bytes, Range range, uint32_t offset = 0);
  ValueId inRange(ValueId v, Range interval);
  ValueId add(ValueId a, ValueId b);
  ValueId sub(ValueId a, ValueId b);
  ValueId mul(ValueId a, ValueId b);
  /// Address of the element that `index` selects. The array holds `count` elements of `stride` bytes
  /// at `stateOffset`; its first element belongs to the smallest value that `index` can take.
  ValueId element(ValueId index, uint32_t stateOffset, uint32_t stride, uint64_t count);
  void filter(std::span<const ValueId> predicates);
  ValueId lookup(uint32_t tableOffset, ValueId key);
  ValueId insert(uint32_t tableOffset, uint32_t entryBytes);
  void store(ValueId address, uint32_t offset, uint8_t bytes, ValueId v);
  /// `target` is an address or {kState}.
  void sum(ValueId target, uint32_t offset, ValueId v);
  void count(ValueId target, uint32_t offset);

  /// Counts the uses reachable from a root; dead values end up with zero.
  void countUses();

  uint64_t maxRows() const { return maxRows_; }
  std::span<const Inst> insts() const { return insts_; }
  const Inst& operator[](ValueId v) const { return insts_[v.index]; }
  Range range(ValueId v) const { return ranges_[v.index]; }
  Range interval(const Inst& inRange) const { return intervals_[inRange.b]; }
  std::span<const ValueId> operands(const Inst& filter) const { return std::span(operands_).subspan(filter.a, filter.b); }
  /// Includes tables whose lookups and inserts are unreachable: an empty table still has to be built.
  std::span<const Table> tables() const { return tables_; }
  std::string dump() const;

private:
  ValueId append(Inst inst, Range range);
  void addTable(Table table);

  uint64_t maxRows_;
  bool unreachable_ = false; // a filter that is always false came before
  std::pmr::vector<Inst> insts_;
  std::pmr::vector<Range> ranges_; // parallel to insts_
  std::pmr::vector<Range> intervals_;
  std::pmr::vector<ValueId> operands_;
  std::pmr::vector<Table> tables_;
};

} // namespace umb::ir

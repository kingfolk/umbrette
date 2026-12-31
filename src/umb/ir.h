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
  Load,    // a = column index
  InRange, // a = value, b = index into intervals()
  Mul,     // a, b = values
  // Roots: instructions with an effect.
  Filter, // a = first operand in operands(), b = operand count
  Sum,    // a = value, b = state offset in bytes
  Count,  // b = state offset in bytes
};

struct ValueId {
  uint32_t index;
  bool operator==(const ValueId&) const = default;
};

struct Inst {
  Op op;
  uint8_t bytes = 0;    // Load: element size
  bool checked = false; // Sum: the total may exceed 64 bits
  uint32_t a = 0, b = 0;
  uint32_t uses = 0; // filled in by countUses()
};
static_assert(sizeof(Inst) == 16);

class Function {
public:
  /// `maxRows` bounds how many rows one state will ever see, over all morsels.
  Function(std::pmr::memory_resource* arena, uint64_t maxRows)
      : maxRows_(maxRows), insts_(arena), ranges_(arena), intervals_(arena), operands_(arena) {}

  ValueId constant(uint64_t v);
  ValueId load(uint32_t column, uint8_t bytes, Range range);
  ValueId inRange(ValueId v, Range interval);
  ValueId mul(ValueId a, ValueId b);
  void filter(std::span<const ValueId> predicates);
  void sum(uint32_t stateOffset, ValueId v);
  void count(uint32_t stateOffset);

  /// Counts the uses reachable from a root; dead values end up with zero.
  void countUses();

  uint64_t maxRows() const { return maxRows_; }
  std::span<const Inst> insts() const { return insts_; }
  const Inst& operator[](ValueId v) const { return insts_[v.index]; }
  Range range(ValueId v) const { return ranges_[v.index]; }
  Range interval(const Inst& inRange) const { return intervals_[inRange.b]; }
  std::span<const ValueId> operands(const Inst& filter) const { return std::span(operands_).subspan(filter.a, filter.b); }
  std::string dump() const;

private:
  ValueId append(Inst inst, Range range);

  uint64_t maxRows_;
  bool unreachable_ = false; // a filter that is always false came before
  std::pmr::vector<Inst> insts_;
  std::pmr::vector<Range> ranges_; // parallel to insts_
  std::pmr::vector<Range> intervals_;
  std::pmr::vector<ValueId> operands_;
};

} // namespace umb::ir

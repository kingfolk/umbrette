#pragma once
// Expression IR of one pipeline: a flat array of 16-byte instructions in SSA form.
//
// There is no control flow graph. The loop over the morsel is implicit, and a Filter leaves the
// current iteration, so each instruction is dominated by everything before it.
//
// A plan names tables and sums by where they lie in the state of the query. Generated code never sees the state. It
// gets a frame, which every worker has for itself and which holds what this one pipeline uses: where the
// tables are, and the worker's share of the sums. Function decides where in the frame these go.
//
// Every value carries the range it can take. This one mechanism does three jobs: a range that is a
// single point is a constant, a predicate whose outcome the range decides folds away, and a sum
// whose worst case fits 64 bits needs no overflow check. The worst case of a sum takes in everything that
// changes the same field: other sums and counts of the pipeline, and what earlier pipelines left there.
#include <cstdint>
#include <memory_resource>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#include "umb/aggregate.h"
#include "umb/vector_filter.h"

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
/// The range of a result. These throw if it might not fit 64 bits or be negative.
Range sumOf(Range x, Range y);
Range differenceOf(Range x, Range y);
Range productOf(Range x, Range y);

enum class Op : uint8_t {
  Const,   // value is range.lo
  Load,    // a = column index; 8 bytes: the word of a 16-byte string at `offset`
  Byte,    // the character at position `offset` of the text in column a
  RowId,   // number of the current row
  InRange, // a = value, b = index into intervals()
  Compare, // a, b = values, bytes = Relation
  Add,     // a, b = values; a constant is always b
  Sub,     // a, b = values
  Mul,     // a, b = values; a constant is always b
  Map,     // entry a of a table of bytes that is part of the code; b = its position in mapBytes()
  Element, // address of element a of an array in the frame: frame + (int32_t)b + a * offset
  // Roots: instructions with an effect.
  Filter, // a = first operand in operands(), b = operand count
  Lookup, // address of the entry with key a in the hash table whose access is at frame + b, `offset` = entry size;
          // skips the row if there is none. `bytes` is the size of the table's keys
  At,     // address of entry a of the dense table whose access is at frame + b, `offset` = entry size; skips the row
          // if the table ends before it. If bytes = 1 it is not the address but a, for sums in arrays of the worker
  Field,  // a = address, offset = field, bytes = its size. A value, but one that depends on when it is read
  Insert, // address of a new entry of `offset` bytes in the hash table at frame + b; `bytes` as for Lookup
  Store,  // a = value, b = address, offset = field, bytes = its size
  Sum,    // a = value, b = address or kFrame, offset = field
  Count,  // b = address or kFrame, offset = field
  Min,    // a = value, b = address of a shared entry, offset = field, bytes = its size
  Max,    // like Min
};

enum class Relation : uint8_t { Less, LessEqual, Equal, NotEqual };

struct ValueId {
  uint32_t index;
  bool operator==(const ValueId&) const = default;
};

/// A hash table or a dense table that the pipeline uses.
struct Table {
  uint32_t stateOffset; // of the table itself
  uint32_t frameOffset; // of the access to it that generated code uses
  uint32_t entryBytes; // of new entries, 0 if the pipeline only looks up
  bool dense;
  bool merged = false; // the runtime may add up new entries with the same key
  // Filled in by boundSums(), for the field of an entry for which they are worst:
  uint64_t added = 0;         // the most by which the pipeline raises it, or UINT64_MAX
  uint64_t room = UINT64_MAX; // the most that it may hold before, because the pipeline does not check every sum
};

/// How large the sums in the entries of each table can be after the pipelines so far. An estimate would not do:
/// the next pipeline drops overflow checks because of it.
class SumBounds {
public:
  uint64_t of(uint32_t stateOffset) const {
    for (const Bound& b : bounds_)
      if (b.stateOffset == stateOffset) return b.largest;
    return 0;
  }
  /// Takes note of a pipeline that runs after the others.
  void add(std::span<const Table> tables);

private:
  struct Bound {
    uint32_t stateOffset;
    uint64_t largest;
  };
  std::vector<Bound> bounds_; // only tables that have sums
};
/// The sum, or UINT64_MAX if that is too small.
constexpr uint64_t addSaturating(uint64_t a, uint64_t b) { return a > UINT64_MAX - b ? UINT64_MAX : a + b; }

/// A sum in the entries of a dense table for which each worker has an array of its own. The runtime adds the
/// arrays to the entries at the end. A count has one byte there, and when this is full, the generated code adds
/// 256 to the entry. So the arrays are small, and workers hardly ever write to the same cache lines.
struct OwnSum {
  uint32_t stateOffset; // of the table
  uint32_t entryBytes;
  uint32_t field;
  uint8_t bytes; // 1 or 8
};

/// Aggregates in the frame, which the runtime merges into the state at the end.
struct Merge {
  uint32_t frameOffset, stateOffset;
  Cells cells;
  const Aggregation* kind;
};

/// Accumulator target: a field of the frame itself, kept in a register during the loop.
inline constexpr uint32_t kFrame = UINT32_MAX;

struct Inst {
  Op op;
  uint8_t bytes = 0;        // Load, Field, Store, Min, Max: element size
  uint16_t checked : 1 = 0; // Sum, Count: the field may exceed 64 bits. Filled in by boundSums()
  uint16_t offset : 15 = 0;
  uint32_t a = 0, b = 0;
  uint32_t uses = 0; // filled in by countUses()
};
static_assert(sizeof(Inst) == 16);

class Function {
public:
  /// `maxRows` bounds how many rows one state will ever see, over all morsels.
  Function(std::pmr::memory_resource* arena, uint64_t maxRows)
      : maxRows_(maxRows), insts_(arena), ranges_(arena), intervals_(arena), operands_(arena), tables_(arena), ownSums_(arena),
        arrays_(arena), merges_(arena), mapBytes_(arena) {
    insts_.reserve(32); // enough for most pipelines
    ranges_.reserve(32);
  }

  ValueId constant(uint64_t v);
  ValueId load(uint32_t column, uint8_t bytes, Range range, uint32_t offset = 0);
  ValueId textByte(uint32_t column, uint32_t position);
  ValueId rowId();
  ValueId inRange(ValueId v, Range interval);
  ValueId compare(Relation relation, ValueId a, ValueId b);
  ValueId add(ValueId a, ValueId b);
  ValueId sub(ValueId a, ValueId b);
  ValueId mul(ValueId a, ValueId b);
  /// table[v - lo], where lo is the smallest value that `v` can take. The table has to cover them all.
  ValueId map(ValueId v, std::span<const uint8_t> table);
  /// Address of the element that `index` selects. The array holds `count` elements of `stride` bytes
  /// at `stateOffset`; its first element belongs to the smallest value that `index` can take.
  ValueId element(ValueId index, uint32_t stateOffset, uint32_t stride, uint64_t count);
  void filter(std::span<const ValueId> predicates);
  /// Has to come before everything that has an effect, because the runtime applies it first.
  void like(uint32_t column, const LikePattern& pattern, bool wanted);
  /// This and the following name tables by their offset in the state.
  ValueId lookup(uint32_t tableOffset, uint32_t entryBytes, ValueId key, uint8_t keyBytes);
  /// With `own`, the result may only be the target of `sum` and `count`, which then use arrays of the worker.
  ValueId at(uint32_t tableOffset, uint32_t entryBytes, ValueId key, bool own = false);
  /// `merged`: entries with the same key are allowed, and the runtime may add up their fields.
  ValueId insert(uint32_t tableOffset, uint32_t entryBytes, uint8_t keyBytes, bool merged = false);
  ValueId field(ValueId address, uint32_t offset, uint8_t bytes, Range range);
  void store(ValueId address, uint32_t offset, uint8_t bytes, ValueId v);
  /// `target` is an address, or {kFrame} for a field at `offset` in the state. `kind` tells how to merge what each
  /// worker has; entries of tables are shared, so there is nothing to merge.
  void sum(ValueId target, uint32_t offset, ValueId v, const Aggregation& kind = kAddition);
  void count(ValueId target, uint32_t offset, const Aggregation& kind = kAddition);
  /// Op::Min or Op::Max. `address` comes from `lookup` or `at`.
  void extreme(Op op, ValueId address, uint32_t offset, uint8_t bytes, ValueId v);

  /// Counts the uses reachable from a root; dead values end up with zero.
  void countUses();
  /// Decides which sums and counts need an overflow check. `earlier` tells what the tables can hold already; the
  /// aggregates of the state do not matter, because every worker starts from zero and the runtime checks when it
  /// merges them.
  void boundSums(const SumBounds& earlier = {});

  uint64_t maxRows() const { return maxRows_; }
  std::span<const Inst> insts() const { return insts_; }
  const Inst& operator[](ValueId v) const { return insts_[v.index]; }
  Range range(ValueId v) const { return ranges_[v.index]; }
  Range interval(const Inst& inRange) const { return intervals_[inRange.b]; }
  std::span<const ValueId> operands(const Inst& filter) const { return std::span(operands_).subspan(filter.a, filter.b); }
  /// Includes tables whose lookups and inserts are unreachable: an empty table still has to be built.
  std::span<const Table> tables() const { return tables_; }
  std::span<const OwnSum> ownSums() const { return ownSums_; }
  /// Whether an accumulator is one of these. They have the same order as the instructions.
  bool isOwnSum(const Inst& i) const {
    return (i.op == Op::Sum || i.op == Op::Count) && i.b != kFrame && insts_[i.b].op == Op::At && insts_[i.b].bytes;
  }
  std::span<const uint8_t> mapBytes() const { return mapBytes_; }
  const std::optional<TextFilter>& text() const { return text_; }
  std::span<const Merge> merges() const { return merges_; }
  uint32_t frameBytes() const { return arrayBytes_ ? kHeadBytes + arrayBytes_ : headBytes_; }
  std::string dump() const;

private:
  /// A frame begins with the accesses to tables and the single sums, which instructions reach with an immediate
  /// offset. Arrays follow, however large they are.
  static constexpr uint32_t kHeadBytes = 512;
  struct Array {
    uint32_t stateOffset, frameOffset, count;
  };

  ValueId append(Inst inst, Range range);
  /// Makes room in the head of the frame.
  uint32_t allocate(uint32_t bytes);
  /// Takes note of the table and returns the frame offset of its access.
  uint32_t addTable(Table table);
  void accumulate(Inst inst, const Aggregation& kind);
  /// Frame offset of an aggregate that the worker keeps for the one at `stateOffset`.
  uint32_t merge(uint32_t stateOffset, const Aggregation& kind);
  /// Joins the field with its neighbors.
  void merge(Merge field);
  /// Whether both addresses lead to the same table.
  bool sameTable(uint32_t address, uint32_t other) const;
  /// Frame offset of the table or array, in an entry of which the instruction changes a field; or kFrame.
  uint32_t targetOf(const Inst& i) const;

  uint64_t maxRows_;
  bool unreachable_ = false; // a filter that is always false came before
  std::pmr::vector<Inst> insts_;
  std::pmr::vector<Range> ranges_; // parallel to insts_
  std::pmr::vector<Range> intervals_;
  std::pmr::vector<ValueId> operands_;
  std::pmr::vector<Table> tables_;
  std::pmr::vector<OwnSum> ownSums_;
  uint32_t headBytes_ = 0, arrayBytes_ = 0;
  std::pmr::vector<Array> arrays_;
  std::pmr::vector<Merge> merges_; // no two overlap or could be one
  std::pmr::vector<uint8_t> mapBytes_;
  std::optional<TextFilter> text_;
};

} // namespace umb::ir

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
// Values are never negative. A plan that needs negative ones keeps them at a distance that it knows, see compiled_plan.cpp;
// only the steps in between wrap around, as 64-bit arithmetic does.
//
// Every value carries the range it can take. This one mechanism does three jobs: a range that is a
// single point is a constant, a predicate whose outcome the range decides folds away, and a sum
// whose worst case fits 64 bits needs no overflow check. The worst case of a sum takes in everything that
// changes the same field: other sums and counts of the pipeline, and what earlier pipelines left there.
#include <algorithm>
#include <cstdint>
#include <memory_resource>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#include "umb/aggregate.h"
#include "umb/row_store.h"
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
  Load,    // a = column index; 16 bytes: a string, of which the value is the word at `offset`
  Byte,    // the character at position `offset` of the text in column a
  RowId,   // number of the current row
  InRange, // a = value, b = index into intervals_, see interval and known
  Compare, // a, b = values, bytes = Relation
  Add,     // a, b = values; a constant is always b
  Sub,     // a, b = values
  Mul,     // a, b = values; a constant is always b
  AddChecked, // a, b = numbers with a sign, as is the result. Ends the query if that does not fit
  SubChecked,
  MulChecked,
  Narrow,  // a = lower and b = upper half of a number with a sign, which is then a. Ends the query if that does not fit
  Float,   // a, b = the bits of doubles; bytes = FloatOp. Comparisons give a bit
  Param,   // the 8 bytes at b in the state, which are the same for all rows
  Map,     // entry a of a table; b = index into intervals_, see mapOrigin. The table has bytes and is part of the code, or if bytes = 4, it has entries of this size and lies elsewhere
  Bit,     // 1 if predicate a holds, else 0
  And,     // a, b = bits
  Or,      // a, b = bits
  Element, // address of element a of an array in the frame: frame + (int32_t)b + a * offset
  // Roots: instructions with an effect.
  Filter, // a = first operand in operands(), b = operand count
  Lookup, // address of the entry with key a in the hash table whose access is at frame + b, `offset` = entry size;
          // skips the row if there is none. `bytes` is the size of the table's keys plus what Match adds
  At,     // address of entry a of the dense table whose access is at frame + b, `offset` = entry size; skips the row
          // if the table ends before it. `bytes` is what Place says
  Field,  // a = address, offset = field, bytes = its size. A value, but one that depends on when it is read
  Insert, // address of a new entry of `offset` bytes in the hash table at frame + b; `bytes` = size of the keys
  Append, // address of a new row of `offset` bytes in the row store whose access is at frame + b
  Upsert, // address of the group with the `bytes` keys at operands()[a], 8 bytes each, in the row store at frame + b. It
          // is a new row if the worker does not find it at once, so there can be several rows for a group. `bytes` can have
          // kParted as well
  Init,   // like Store, but only if the Upsert just before has made a new row
  Store,  // a = value, b = address, offset = field, bytes = its size
  StoreNew, // like Store, but leaves the field alone if it has the value already. Else workers that write the same would
            // take the cache line from each other
  Claim,  // like Store for a value that is not zero, but ends the query if the field was not zero before. Workers can do
          // this with the same entry at the same time
  Sum,    // a = value, b = address or kFrame, offset = field
  Count,  // b = address or kFrame, offset = field
  SumWide,  // like Sum for a number with a sign and a field of 128 bits, which is always enough
  SumFloat, // like Sum for doubles. Not for shared entries
  Min,    // a = value, b = address or kFrame, offset = field, bytes = its size
  Max,    // like Min
};

enum class Relation : uint8_t { Less, LessEqual, Equal, NotEqual };
/// FromInt: a = b = number with a sign; FromWide: a, b = its lower and upper 64 bits. Floor, Ceiling and Nearest: a = b, and the
/// result is a whole number with a sign. If that does not fit, they end the query.
enum class FloatOp : uint8_t { Add, Sub, Mul, Div, FromInt, FromWide, Floor, Ceiling, Nearest, Less, LessEqual, Equal };

/// Which entries a lookup passes on. These can be combined.
enum Match : uint8_t {
  kFirst = 0,     // one of those with the key
  kEach = 16,     // all of them: what follows runs for every one
  kOptional = 32, // if there is none, kNoEntry, or kNoDenseEntry
};
/// What is special about an entry of a dense table. These can be combined, also with kOptional.
enum Place : uint8_t {
  kShared = 0,
  kOwn = 1,    // not its address but its position, for sums in arrays of the worker
  kInside = 2, // the table does not end before it for sure
};
/// Added to the number of keys of an Upsert that always makes a new row, in one of the worker's RowParts.
inline constexpr uint8_t kParted = 8;
/// Stands for the entry that a lookup has not found. All its bytes are zero, except that the link is not an address.
inline constexpr uint32_t kNoEntryBytes = 4096;
extern const std::byte* const kNoEntry;
/// The same for dense tables, whose entries have no link. All its bytes are zero.
extern const std::byte* const kNoDenseEntry;
/// The link of kNoEntry, which no other entry in a table has.
inline constexpr uint64_t kNoLink = 1;

struct ValueId {
  uint32_t index;
  bool operator==(const ValueId&) const = default;
};

/// A hash table, a dense table or a row store that the pipeline uses.
struct Table {
  uint32_t stateOffset; // of the table itself
  uint32_t frameOffset; // of the access to it that generated code uses
  uint32_t entryBytes; // of new entries, 0 if the pipeline only looks up
  bool dense;
  bool rows = false;
  uint8_t keys = 0; // of the groups in a row store
  bool parted = false; // which divides them at once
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
  uint8_t bytes = 0;        // Load, Field, Store, Init, Min, Max: element size. Sum: 1 if the sum wraps around
  uint16_t checked : 1 = 0; // Sum, Count: the field may exceed 64 bits. Filled in by boundSums(). Min, Max: see `extreme`
  uint16_t offset : 15 = 0;
  uint32_t a = 0, b = 0;
  uint32_t uses = 0; // filled in by countUses()
};
static_assert(sizeof(Inst) == 16);

class Function {
public:
  /// `maxRows` bounds how many rows one state will ever see, over all morsels. `headBytes` is the room for accesses to
  /// tables and for single sums.
  Function(std::pmr::memory_resource* arena, uint64_t maxRows, uint32_t headBytes = kHeadBytes)
      : maxRows_(maxRows), rowBound_(maxRows), maxHeadBytes_(headBytes), insts_(arena), ranges_(arena), intervals_(arena), operands_(arena), tables_(arena), ownSums_(arena),
        arrays_(arena), merges_(arena), rowMerges_(arena), mapBytes_(arena), texts_(arena) {
    insts_.reserve(64); // enough for most pipelines
    ranges_.reserve(64);
    intervals_.reserve(16);
    operands_.reserve(8);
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
  /// Op::Add, Sub or Mul modulo 2^64, where the caller knows the range of the result. A constant has to be `b`.
  ValueId wrap(Op op, ValueId a, ValueId b, Range range = {0, UINT64_MAX});
  /// Op::AddChecked, SubChecked or MulChecked. All numbers have a sign, so their ranges say nothing.
  ValueId checked(Op op, ValueId a, ValueId b);
  /// A number of 128 bits with a sign as one of 64, see Op::Narrow.
  ValueId narrow(ValueId low, ValueId high);
  ValueId floating(FloatOp op, ValueId a, ValueId b);
  ValueId param(uint32_t stateOffset, Range range);
  /// Tells that the value is in this range, too. The caller has to be right, except about what is never looked at, such as
  /// the place of a constant null. Then the two ranges may have nothing in common, and the old one stays.
  void assume(ValueId v, Range range) {
    Range& r = ranges_[v.index];
    const Range both{std::max(r.lo, range.lo), std::min(r.hi, range.hi)};
    if (both.lo <= both.hi) r = both;
  }
  /// A predicate as a value, which is 1 or 0.
  ValueId bit(ValueId predicate);
  ValueId both(ValueId bit, ValueId other);
  ValueId either(ValueId bit, ValueId other);
  /// table[v - lo], where lo is the smallest value that `v` can take. The table has to cover them all.
  ValueId map(ValueId v, std::span<const uint8_t> table);
  /// The same with a table that has to exist as long as the code. All its entries are in `results`.
  ValueId map(ValueId v, std::span<const uint32_t> table, Range results);
  /// Address of the element that `index` selects. The array holds `count` elements of `stride` bytes
  /// at `stateOffset`; its first element belongs to the index `first`, or else to the smallest value that `index` can take.
  ValueId element(ValueId index, uint32_t stateOffset, uint32_t stride, uint64_t count, uint64_t first = UINT64_MAX);
  void filter(std::span<const ValueId> predicates);
  /// Only rows whose text passes. Has to come before everything that has an effect, because the runtime applies it first.
  void filter(const TextFilter& text);
  /// The same as a bit for each row, for which the runtime makes a column of bytes at the position `into`.
  ValueId derive(TextFilter text, uint32_t into);
  /// This and the following name tables by their offset in the state.
  /// `tableRows` is how many entries there can be, which matters with kEach only.
  ValueId lookup(uint32_t tableOffset, uint32_t entryBytes, ValueId key, uint8_t keyBytes, int match = kFirst, uint64_t tableRows = 1);
  /// With kOwn, the result may only be the target of `sum` and `count`, which then use arrays of the worker.
  ValueId at(uint32_t tableOffset, uint32_t entryBytes, ValueId key, int place = kShared);
  /// The same with kOwn for an entry that `at` has found.
  ValueId own(ValueId entry);
  /// `merged`: entries with the same key are allowed, and the runtime may add up their fields.
  ValueId insert(uint32_t tableOffset, uint32_t entryBytes, uint8_t keyBytes, bool merged = false);
  /// A new row of a RowStore, with any content.
  ValueId newRow(uint32_t storeOffset, uint32_t rowBytes);
  /// A row begins with its keys. What is not set by `init`, which has to follow at once, is zero in new rows.
  /// If `parted`, every row is a new one.
  ValueId upsert(uint32_t storeOffset, uint32_t rowBytes, std::span<const ValueId> keys, bool parted = false);
  void init(ValueId address, uint32_t offset, uint8_t bytes, ValueId v);
  ValueId field(ValueId address, uint32_t offset, uint8_t bytes, Range range);
  void store(ValueId address, uint32_t offset, uint8_t bytes, ValueId v);
  /// See Op::StoreNew.
  void storeNew(ValueId address, uint32_t offset, uint8_t bytes, ValueId v);
  /// See Op::Claim.
  void claim(ValueId address, uint32_t offset, uint8_t bytes, ValueId v);
  /// `target` is an address, or {kFrame} for a field at `offset` in the state. `kind` tells how to merge what each
  /// worker has; entries of tables are shared, so there is nothing to merge.
  void sum(ValueId target, uint32_t offset, ValueId v, const Aggregation& kind = kAddition);
  void count(ValueId target, uint32_t offset, const Aggregation& kind = kAddition);
  /// A sum of numbers with a sign, of which the caller knows that it fits.
  void sumWrapping(ValueId target, uint32_t offset, ValueId v);
  /// For a field of 128 bits. `v` is a number with a sign.
  void sumWide(ValueId target, uint32_t offset, ValueId v);
  void sumFloat(ValueId target, uint32_t offset, ValueId v);
  /// Op::Min or Op::Max. In the state or in groups it has to be Max with 8 bytes.
  /// With `readFirst`, a worker only writes what changes the field, for fields of a shared entry that most values do not change.
  void extreme(Op op, ValueId address, uint32_t offset, uint8_t bytes, ValueId v, bool readFirst = false);

  /// Counts the uses reachable from a root; dead values end up with zero.
  void countUses();
  /// Decides which sums and counts need an overflow check. `earlier` tells what the tables can hold already; the
  /// aggregates of the state do not matter, because every worker starts from zero and the runtime checks when it
  /// merges them.
  void boundSums(const SumBounds& earlier = {});

  uint64_t maxRows() const { return maxRows_; }
  /// How often the end of the pipeline can be reached: joins can pass on several matches for a row.
  uint64_t rowBound() const { return rowBound_; }
  std::span<const ValueId> keysOf(const Inst& upsert) const { return std::span(operands_).subspan(upsert.a, upsert.bytes & ~kParted); }
  std::span<const Inst> insts() const { return insts_; }
  const Inst& operator[](ValueId v) const { return insts_[v.index]; }
  Range range(ValueId v) const { return ranges_[v.index]; }
  Range interval(const Inst& inRange) const { return intervals_[inRange.b]; }
  /// Of an InRange: the range that the value had when this was added. What has been assumed since may be true only for
  /// rows that pass, so the test must not rely on it.
  Range known(const Inst& inRange) const { return intervals_[inRange.b + 1]; }
  /// Of a Map: how far the entry for the value 0 lies from the first map, which may be before it. Or its address, if the table is not part of the code.
  int64_t mapOrigin(const Inst& map) const { return static_cast<int64_t>(intervals_[map.b].lo - intervals_[map.b].hi); }
  std::span<const ValueId> operands(const Inst& filter) const { return std::span(operands_).subspan(filter.a, filter.b); }
  /// Includes tables whose lookups and inserts are unreachable: an empty table still has to be built.
  std::span<const Table> tables() const { return tables_; }
  std::span<const OwnSum> ownSums() const { return ownSums_; }
  /// Whether an accumulator is one of these. They have the same order as the instructions.
  bool isOwnSum(const Inst& i) const {
    return (i.op == Op::Sum || i.op == Op::Count) && i.b != kFrame && insts_[i.b].op == Op::At && insts_[i.b].bytes & kOwn;
  }
  std::span<const uint8_t> mapBytes() const { return mapBytes_; }
  std::span<const TextFilter> texts() const { return texts_; }
  /// Whether the runtime drops rows because of their text.
  bool filtersText() const { return filtersText_; }
  std::span<const Merge> merges() const { return merges_; }
  /// What to do with rows of the same group that several workers have.
  std::span<const RowMerge> rowMerges() const { return rowMerges_; }
  uint32_t frameBytes() const { return arrayBytes_ ? maxHeadBytes_ + arrayBytes_ : headBytes_; }
  std::string dump() const;

  /// A frame begins with the accesses to tables and the single sums, which instructions reach with an immediate
  /// offset. Arrays follow, however large they are.
  static constexpr uint32_t kHeadBytes = 512, kMaxHeadBytes = 16384;

private:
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
  uint32_t merge(uint32_t stateOffset, const Aggregation& kind, uint32_t bytes = sizeof(uint64_t));
  /// Joins the field with its neighbors.
  void merge(Merge field);
  /// Whether both addresses lead to the same table.
  bool sameTable(uint32_t address, uint32_t other) const;
  /// Frame offset of the table or array, in an entry of which the instruction changes a field; or kFrame.
  uint32_t targetOf(const Inst& i) const;

  uint64_t maxRows_, rowBound_;
  uint32_t maxHeadBytes_;
  bool unreachable_ = false; // a filter that is always false came before
  std::pmr::vector<Inst> insts_;
  std::pmr::vector<Range> ranges_; // parallel to insts_
  std::array<uint64_t, 4> loaded_{}; // one bit for each column that has been loaded before
  std::pmr::vector<Range> intervals_; // of InRange: that and what was known; of Map: the position of its bytes and the smallest value
  std::pmr::vector<ValueId> operands_;
  std::pmr::vector<Table> tables_;
  std::pmr::vector<OwnSum> ownSums_;
  uint32_t headBytes_ = 0, arrayBytes_ = 0;
  std::pmr::vector<Array> arrays_;
  std::pmr::vector<Merge> merges_; // no two overlap or could be one
  std::pmr::vector<RowMerge> rowMerges_;
  std::pmr::vector<uint8_t> mapBytes_;
  std::pmr::vector<TextFilter> texts_;
  bool filtersText_ = false;
};

} // namespace umb::ir

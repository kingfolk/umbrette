#pragma once
// Code for a plan that is data, see plan.h.
//
// Compiling takes three kinds of memory. The plan belongs to the caller and is not needed afterwards. What is worked out
// about it, such as types, lies in a buffer that goes when the constructor returns, and the IR of each pipeline in the
// arena of the Compiler, which the next pipeline takes over. Only what running needs stays, in the CompiledPlan. It never
// changes, so it can run several times and in several threads at once: what belongs to one execution is made by `run`.
#include <array>
#include <cstdint>
#include <memory_resource>
#include <optional>
#include <span>
#include <vector>

#include "umb/codegen.h"
#include "umb/layout.h"
#include "umb/plan.h"
#include "umb/result.h"

namespace umb::plan {

/// A hash table or other rows that a pipeline uses.
struct TableUse {
  uint32_t table;
  Access access;
};
/// A pipeline as the schedule sees it.
struct Stage {
  uint64_t after = 0; // a bit for each pipeline that has to be finished before this one begins
  std::span<const TableUse> uses = {};
  uint64_t releases = 0; // a bit for each table that is given back when this pipeline is done
};
/// Throws unless every table is filled by one pipeline, which is finished before others use it, and no pipeline can read
/// or change a table while another one changes it, nor after it was given back. Aggregates of workers that change the same entries at the same time
/// are not a problem: Access::Update stands for atomic instructions.
void checkSchedule(std::span<const Stage> stages);

/// Depends on the schemas of the tables, but not on the tables themselves.
class CompiledPlan {
public:
  /// `tables` has an element for each number of a table. Throws ir::CompileError if the plan makes no sense or needs
  /// something that is not there yet. Plans that make no sense are found before there is any code. The code works for
  /// tables with the same schemas and at most as many rows.
  CompiledPlan(Compiler& compiler, const Plan& plan, std::span<const TableData> tables, Strategy strategy);
  CompiledPlan(const CompiledPlan&) = delete;

  /// Runs the pipelines one after the other, each on all workers. Can run several times at once, since each has a state of
  /// its own, and `parameters` are only read before the first pipeline begins. Throws std::overflow_error if a number does
  /// not fit, std::runtime_error if two rows of a HashBuild have the same key and it refuses that, if a Scalar has several
  /// rows or if there is not enough memory, and std::invalid_argument if these are not tables like those it was compiled
  /// for or if a parameter is missing or outside of its range.
  Result run(std::span<const TableData> tables, std::span<const ParameterValue> parameters, WorkerPool& pool = WorkerPool::serial()) const;
  Result run(std::span<const TableData> tables, WorkerPool& pool = WorkerPool::serial()) const { return run(tables, {}, pool); }

  /// In the order in which they run.
  std::vector<Stage> stages() const;
  /// Bytes of machine code.
  size_t codeBytes() const;

private:
  class Planner;
  static constexpr uint32_t kNone = UINT32_MAX;
  struct Pipeline {
    std::optional<CompiledPipeline> code; // made last, when the whole plan has been checked
    uint32_t table;                       // that it scans, or kNone
    uint32_t source;                      // else the position in sources_ of the rows that it takes
    uint64_t after;
    uint32_t firstUse, useCount; // in uses_
  };
  /// Cleanup: the table is not needed after this pipeline.
  struct Release {
    enum class Kind : uint8_t { Hashed, Rows, Direct };
    uint32_t pipeline, table; // their numbers
    Kind kind;
    HashTableSlot<void> hashed;
    RowsSlot rows;
    DenseSlot direct;
  };
  /// Setup: makes the entries of a dense table before the pipeline that fills it. How many is known while compiling, or
  /// depends on the largest number in rows that an earlier pipeline has left or in a column of a table.
  struct Reserve {
    enum class By : uint8_t { Count, Rows, Column };
    uint32_t pipeline;
    DenseSlot table;
    uint32_t stride;
    uint64_t count;       // at most
    By by = By::Count;
    RowSource source = {}; // the rows with the number,
    uint32_t from = 0;     // or the table,
    uint32_t field = 0;    // where it is there, or the number of the column,
    uint64_t atLeast = 0;  // if it is not less than this,
    uint64_t more = 0;     // and how much larger the number of entries is
  };
  /// What is left to do for the rows of a pipeline when it has finished.
  struct Finish {
    enum class Kind : uint8_t {
      Key,       // writes a key into each group of an array: group / below % width
      DirectKey, // the same for a dense table
      Single     // copies the only row of a row store to the state
    };
    uint32_t pipeline;
    Kind kind;
    uint32_t rowsAt, stride, count; // of the array, or `rowsAt` is the dense table or the row store and `stride` the size of a row
    uint32_t to;                    // where the key goes in a group, or the row in the state
    uint64_t below = 1, width = 1;
    uint8_t bytes = sizeof(uint64_t); // of the key
  };
  /// Setup: where a parameter lies in the state, as its distance from `base`, and 0 for null.
  struct Bound {
    uint32_t expression; // while the plan is compiled
    Parameter parameter;
    Handle slot;
    uint64_t base;
  };
  struct Input {
    uint32_t table;
    const TableSchema* schema;
    uint64_t maxRows;
  };
  std::span<const TableUse> usesOf(const Pipeline& p) const;
  void finish(const Finish& f, std::byte* state, WorkerPool& pool) const;

  std::array<std::byte, 1536> buffer_; // what most plans need, apart from pipelines_
  std::pmr::monotonic_buffer_resource memory_{buffer_.data(), buffer_.size()};
  StateLayout layout_{&memory_};
  CodeBlock code_; // of all pipelines
  std::vector<Pipeline> pipelines_;
  std::pmr::vector<TableUse> uses_{&memory_};
  std::pmr::vector<Release> releases_{&memory_};
  std::pmr::vector<Finish> finishes_{&memory_};
  std::pmr::vector<Reserve> reserves_{&memory_};
  std::pmr::vector<Input> inputs_{&memory_};
  std::pmr::vector<Bound> bounds_{&memory_};
  std::pmr::vector<OutputStep> sources_{&memory_};
  OutputStep output_{&memory_};
};

} // namespace umb::plan

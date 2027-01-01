#pragma once
// Code for a plan that is data, see plan.h.
//
// Compiling takes three kinds of memory. The plan belongs to the caller and is not needed afterwards. What is worked out
// about it, such as types, lies in a buffer that goes when the constructor returns, and the IR of each pipeline in the
// arena of the Compiler, which the next pipeline takes over. Only what running needs stays, in the CompiledPlan.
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

/// A hash table that a pipeline uses.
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

/// Must not outlive the Compiler that made it, nor the columns of the tables.
class CompiledPlan {
public:
  /// `tables` has an element for each number of a table. Throws ir::CompileError if the plan makes no sense or needs
  /// something that is not there yet. Plans that make no sense are found before there is any code.
  CompiledPlan(Compiler& compiler, const Plan& plan, std::span<const TableData> tables, Strategy strategy);
  CompiledPlan(const CompiledPlan&) = delete;

  /// Runs the pipelines one after the other, each on all workers. Throws std::overflow_error if a sum does not fit, and
  /// std::runtime_error if two rows of a HashBuild have the same key.
  Result run(WorkerPool& pool = WorkerPool::serial()) const;

  /// In the order in which they run.
  std::vector<Stage> stages() const;

private:
  class Planner;
  struct Pipeline {
    std::optional<CompiledPipeline> code; // made last, when the whole plan has been checked
    TableData table;
    uint64_t after;
    uint32_t firstUse, useCount; // in uses_
  };
  /// Cleanup: the table is not needed after this pipeline.
  struct Release {
    uint32_t pipeline, table; // their numbers
    HashTableSlot<void> slot;
  };
  std::span<const TableUse> usesOf(const Pipeline& p) const;

  std::array<std::byte, 1536> buffer_; // what most plans need, apart from pipelines_
  std::pmr::monotonic_buffer_resource memory_{buffer_.data(), buffer_.size()};
  StateLayout layout_{&memory_};
  std::vector<Pipeline> pipelines_;
  std::pmr::vector<TableUse> uses_{&memory_};
  std::pmr::vector<Release> releases_{&memory_};
  OutputStep output_{&memory_};
};

} // namespace umb::plan

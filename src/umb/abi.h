#pragma once
// The only boundary between generated code and the C++ runtime.
#include <cstdint>

namespace umb {

enum class Status : uint32_t {
  Ok,
  Overflow,
  Full,     // there is no room for more rows
  Repeated, // two rows have the same key where that must not be
};

/// One unit of work. New inputs are added as fields, so the function signature never changes.
struct Morsel {
  const void* const* columns;
  uint64_t begin, end;           // rows [begin, end), or positions in `selection` if the code uses one
  const uint16_t* selection = {}; // rows to process, relative to `base`
  uint64_t base = 0;
  void* const* own = {}; // the worker's array for each of the pipeline's OwnSums
  const std::byte* state = {}; // of the query, for what is the same for all rows
};

/// Takes in the morsel's rows. `frame` belongs to the worker: it holds the accesses to tables and the worker's
/// aggregates, where the code was compiled to look for them. After Overflow the aggregates are meaningless.
using PipelineFn = Status (*)(const Morsel*, void* frame) noexcept;

} // namespace umb

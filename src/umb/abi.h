#pragma once
// The only boundary between generated code and the C++ runtime.
#include <cstdint>

namespace umb {

enum class Status : uint32_t { Ok = 0, Overflow = 1 };

/// One unit of work. New inputs are added as fields, so the function signature never changes.
struct Morsel {
  const void* const* columns;
  uint64_t begin, end;           // rows [begin, end), or positions in `selection` if the code uses one
  const uint16_t* selection = {}; // rows to process, relative to `base`
  uint64_t base = 0;
  void* const* own = {}; // the worker's array for each of the pipeline's OwnSums
};

/// Adds the morsel's rows to `state`, which no other thread uses. After Overflow the content of `state` is meaningless.
using PipelineFn = Status (*)(const Morsel*, void* state) noexcept;

} // namespace umb

#pragma once
// The only boundary between generated code and the C++ runtime.
#include <cstdint>

namespace umb {

enum class Status : uint32_t { Ok = 0, Overflow = 1 };

/// One unit of work. New inputs are added as fields, so the function signature never changes.
struct Morsel {
  const void* const* columns;
  uint64_t begin, end; // rows [begin, end)
};

/// Adds the morsel's rows to `state`. After Overflow the content of `state` is meaningless.
using PipelineFn = Status (*)(const Morsel*, void* state) noexcept;

} // namespace umb

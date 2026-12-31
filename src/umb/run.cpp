#include <algorithm>

#include "umb/codegen.h"

namespace umb {

Status runPipeline(const PipelineCode& code, const void* const* columns, uint64_t rows, void* state) noexcept {
  if (code.filterCount == 0) {
    static constexpr uint64_t kMorselRows = 1 << 16;
    for (uint64_t begin = 0; begin < rows; begin += kMorselRows) {
      const Morsel morsel{columns, begin, std::min(begin + kMorselRows, rows)};
      if (const Status s = code.fn(&morsel, state); s != Status::Ok) return s;
    }
    return Status::Ok;
  }
  SelectionBuffer selection;
  const std::span filters(code.filters.data(), code.filterCount);
  for (uint64_t begin = 0; begin < rows; begin += kVectorRows) {
    const auto n = static_cast<uint32_t>(std::min<uint64_t>(kVectorRows, rows - begin));
    const uint32_t selected = selectRows(columns, begin, n, filters, selection);
    if (selected == 0) continue;
    const Morsel morsel{columns, 0, selected, selection.data(), begin};
    if (const Status s = code.fn(&morsel, state); s != Status::Ok) return s;
  }
  return Status::Ok;
}

} // namespace umb

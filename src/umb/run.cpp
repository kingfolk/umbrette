#include <algorithm>
#include <stdexcept>

#include "umb/codegen.h"

namespace umb {

namespace {

Status scan(const PipelineCode& code, const void* const* columns, uint64_t rows, void* state) noexcept {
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

} // namespace

Status runPipeline(const PipelineCode& code, const void* const* columns, uint64_t rows, void* state) {
  const auto tables = std::span(code.tables).first(code.tableCount);
  const auto at = [&](const ir::Table& t) -> HashTableBase& {
    return *reinterpret_cast<HashTableBase*>(static_cast<std::byte*>(state) + t.stateOffset);
  };
  for (const auto& t : tables) {
    if (t.entryBytes) at(t).reserve(rows, t.entryBytes);
    else if (!at(t).directory) throw std::logic_error("lookup in a hash table that is not built yet");
  }
  const Status status = scan(code, columns, rows, state);
  if (status == Status::Ok)
    for (const auto& t : tables)
      if (t.entryBytes) at(t).build();
  return status;
}

} // namespace umb

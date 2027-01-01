#pragma once
#include <string_view>

#include "sql/ast.h"
#include "umb/catalog.h"

namespace umb::sql {

/// Rows of values that are separated by commas and perhaps in double quotes. An empty value without quotes is null. Throws
/// std::runtime_error if a value does not have the type of its column.
RawTable readCsv(const ast::CreateTable& table, std::string_view csv);

} // namespace umb::sql

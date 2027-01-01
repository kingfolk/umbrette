#include "sql/csv.h"

#include <algorithm>
#include <bit>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <format>

namespace umb::sql {

namespace {
using Kind = Type::Kind;

/// Returns whether all of it is a number with at most `scale` digits behind the point.
bool parseDecimal(std::string_view s, unsigned scale, int64_t& value) {
  const bool negative = s.starts_with('-');
  if (negative || s.starts_with('+')) s.remove_prefix(1);
  const size_t point = std::min(s.find('.'), s.size());
  const std::string_view whole = s.substr(0, point), rest = s.substr(std::min(point + 1, s.size()));
  if ((whole.empty() && rest.empty()) || rest.size() > scale) return false;
  value = 0;
  for (size_t i = 0; i < whole.size() + scale; ++i) {
    const char c = i < whole.size() ? whole[i] : i - whole.size() < rest.size() ? rest[i - whole.size()] : '0';
    if (c < '0' || c > '9' || __builtin_mul_overflow(value, 10, &value) || __builtin_add_overflow(value, c - '0', &value)) return false;
  }
  if (negative) value = -value;
  return true;
}

bool parseDate(std::string_view s, int64_t& value) {
  int year = 0;
  unsigned month = 0, day = 0;
  const auto part = [&](size_t from, size_t n, auto& to) { return std::from_chars(s.data() + from, s.data() + from + n, to).ptr == s.data() + from + n; };
  if (s.size() != 10 || s[4] != '-' || s[7] != '-' || !part(0, 4, year) || !part(5, 2, month) || !part(8, 2, day)) return false;
  const auto date = std::chrono::year{year} / std::chrono::month{month} / std::chrono::day{day};
  value = (std::chrono::sys_days{date} - std::chrono::sys_days{std::chrono::year{1992} / 1 / 1}).count();
  return date.ok();
}

bool parse(std::string_view s, const Type& type, int64_t& value) {
  switch (type.kind) {
  case Kind::Decimal: return parseDecimal(s, type.scale, value);
  case Kind::Date: return parseDate(s, value);
  case Kind::Bool:
    value = s == "true" || s == "t" || s == "1";
    return value || s == "false" || s == "f" || s == "0";
  case Kind::Double: {
    const std::string text(s);
    char* end = nullptr;
    const double d = std::strtod(text.c_str(), &end);
    value = std::bit_cast<int64_t>(d);
    return !text.empty() && end == text.c_str() + text.size() && d == d; // not a NaN, which we use for null
  }
  default: return false;
  }
}
} // namespace

RawTable readCsv(const ast::CreateTable& table, std::string_view csv) {
  RawTable raw{.name = std::string(table.name)};
  for (const ast::ColumnDefinition& c : table.columns) raw.columns.push_back({.name = std::string(c.name), .type = c.type, .unique = c.unique});
  for (const auto& key : table.keys) {
    std::vector<uint32_t>& columns = raw.uniques.emplace_back();
    for (std::string_view name : key) columns.push_back(static_cast<uint32_t>(std::ranges::find(table.columns, name, &ast::ColumnDefinition::name) - table.columns.begin()));
  }

  std::string quoted;
  while (!csv.empty()) {
    for (size_t i = 0; i < raw.columns.size(); ++i) {
      RawColumn& column = raw.columns[i];
      const auto fail = [&](std::string_view value, const char* what) { throw std::runtime_error(std::format("row {}, column {}: '{}' {}", raw.rows + 1, column.name, value, what)); };
      std::string_view value;
      bool isNull = false;
      if (csv.starts_with('"')) {
        quoted.clear();
        size_t at = 1;
        for (;; ++at) {
          if (at >= csv.size()) fail(quoted.substr(0, 20), "has no end");
          if (csv[at] == '"' && (at + 1 == csv.size() || csv[++at] != '"')) break;
          quoted += csv[at];
        }
        value = quoted;
        csv.remove_prefix(at);
      } else {
        value = csv.substr(0, std::min(csv.find_first_of(",\n\r"), csv.size()));
        isNull = value.empty();
        csv.remove_prefix(value.size());
      }
      const bool last = i + 1 == raw.columns.size();
      if (last && csv.starts_with('\r')) csv.remove_prefix(1);
      if (last ? !csv.empty() && csv[0] != '\n' : !csv.starts_with(',')) fail(value, last ? "is not the last value" : "is the last value");
      if (!csv.empty()) csv.remove_prefix(1);

      if (isNull && table.columns[i].notNull) fail(value, "is null");
      if (isNull && column.nulls.empty()) column.nulls.resize(raw.rows);
      if (isNull || !column.nulls.empty()) column.nulls.push_back(isNull);
      if (column.type.kind == Kind::Text) {
        column.strings.emplace_back(value);
      } else {
        int64_t number = 0;
        if (!isNull && !parse(value, column.type, number)) fail(value, std::format("is not a {}", toString(column.type)).c_str());
        column.numbers.push_back(number);
      }
    }
    ++raw.rows;
  }
  return raw;
}

} // namespace umb::sql

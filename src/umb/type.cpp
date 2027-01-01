#include "umb/type.h"

#include <format>

namespace umb {

std::string toString(const Type& type) {
  switch (type.kind) {
  case Type::Kind::Bool: return "condition";
  case Type::Kind::Decimal: return std::format("decimal({})", type.scale);
  case Type::Kind::Date: return "date";
  case Type::Kind::Char: return "character";
  case Type::Kind::Balance: return "balance";
  case Type::Kind::Key: return std::format("key of {}", type.table < kTables.size() ? kTables[type.table].name : "?");
  case Type::Kind::Enum: return std::format("name such as {}", type.names ? type.names->at(0) : "?");
  case Type::Kind::Count: return "count";
  case Type::Kind::String: return "string";
  case Type::Kind::Text: return "text";
  case Type::Kind::Double: return "double";
  }
  return "?";
}

} // namespace umb

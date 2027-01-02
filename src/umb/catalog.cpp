#include "umb/catalog.h"
#include "umb/like.h"

#include <unistd.h>

#include <algorithm>
#include <bit>
#include <bitset>
#include <cstring>
#include <format>
#include <fstream>
#include <iomanip>
#include <limits>
#include <numeric>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

#include "umb/table.h"

namespace umb {

namespace {
using Kind = Type::Kind;
namespace fs = std::filesystem;

constexpr uint64_t kMaxNames = 1 << 16; // of a dictionary that `makeTable` chooses; maps in code have this size

[[noreturn]] void broken(std::string_view column, std::string_view what) { throw std::runtime_error(std::format("column {}: {}", column, what)); }

/// Bytes of a column, in memory or in a file.
struct Block {
  std::shared_ptr<const void> owner;
  const std::byte* data = nullptr;
  size_t size = 0;
};
Block blockOf(std::vector<std::byte> bytes) {
  auto owner = std::make_shared<std::vector<std::byte>>(std::move(bytes));
  return {owner, owner->data(), owner->size()};
}
Block blockOf(const fs::path& path) {
  auto file = std::make_shared<MappedFile>(path);
  return {file, static_cast<const std::byte*>(file->data()), file->size()};
}

// ---- Strings as one block ---------------------------------------------------------------------------

/// As schema.h describes it.
template <class Range>
std::vector<std::byte> textBlock(const Range& strings) {
  const size_t head = (std::ranges::size(strings) + 1) * sizeof(uint32_t);
  size_t size = head;
  for (std::string_view s : strings) size += s.size();
  if (size > UINT32_MAX) throw std::length_error("a column has more than 4 GiB of text");
  std::vector<std::byte> block(size + kTextPadding);
  size_t at = head, i = 0;
  const auto begin = [&](size_t position) {
    const auto p = static_cast<uint32_t>(position);
    std::memcpy(block.data() + i++ * sizeof(p), &p, sizeof(p));
  };
  for (std::string_view s : strings) {
    begin(at);
    std::ranges::copy(s, reinterpret_cast<char*>(block.data() + at));
    at += s.size();
  }
  begin(at);
  return block;
}
/// How many strings there are. Throws if the block is not one of strings.
uint64_t checkText(std::string_view name, const Block& block) {
  const auto* begins = reinterpret_cast<const uint32_t*>(block.data);
  if (block.size < sizeof(uint32_t) || begins[0] < sizeof(uint32_t) || begins[0] % sizeof(uint32_t) || begins[0] > block.size) broken(name, "malformed text");
  const uint64_t count = begins[0] / sizeof(uint32_t) - 1;
  bool ok = begins[count] + kTextPadding == block.size;
  for (uint64_t i = 0; i < count; ++i) ok &= begins[i] <= begins[i + 1];
  if (!ok) broken(name, "malformed text");
  return count;
}
std::string_view textAt(const Block& block, uint64_t i) {
  const auto* begins = reinterpret_cast<const uint32_t*>(block.data);
  return {reinterpret_cast<const char*>(block.data) + begins[i], begins[i + 1] - begins[i]};
}

// ---- Values -----------------------------------------------------------------------------------------

/// The smallest and the largest value. A null does not count; it is zero, so that it comes last if one is taken away.
template <class T>
std::pair<uint64_t, uint64_t> measure(const std::byte* data, uint64_t rows, bool nullable) {
  const T* values = reinterpret_cast<const T*>(data);
  T lo = std::numeric_limits<T>::max(), hi = 0;
  const T skip = nullable;
  for (uint64_t i = 0; i < rows; ++i) { // vectorizes
    const T v = static_cast<T>(values[i] - skip);
    lo = std::min(lo, v);
    hi = std::max(hi, values[i]);
  }
  if (hi == 0 && nullable) return {0, 0};
  return {uint64_t{lo} + skip, hi};
}

/// Checks that the values are ones of their type and finds their range.
LoadedColumn loadValues(const std::string& name, const ColumnSchema& schema, uint64_t rows, Block block, std::shared_ptr<const Strings> names = {}) {
  LoadedColumn loaded{.data = block.data, .names = names ? names->dictionary() : schema.type.names, .owners = {block.owner}};
  if (names) loaded.owners.push_back(std::move(names));
  if (block.size != rows * schema.bytes) broken(name, "there are not as many values as rows");
  if (schema.type.kind == Kind::Double) {
    loaded.max = UINT64_MAX;
    return loaded;
  }
  if (rows) {
    std::tie(loaded.min, loaded.max) = schema.bytes == 1   ? measure<uint8_t>(block.data, rows, schema.nullable)
                                       : schema.bytes == 2 ? measure<uint16_t>(block.data, rows, schema.nullable)
                                       : schema.bytes == 4 ? measure<uint32_t>(block.data, rows, schema.nullable)
                                                           : measure<uint64_t>(block.data, rows, schema.nullable);
  }
  if (schema.nullable && !loaded.max) return loaded; // no values
  const __int128 lo = __int128{schema.base} + loaded.min, hi = __int128{schema.base} + loaded.max;
  __int128 least = -INT64_MAX, most = INT64_MAX;
  if (schema.type.kind == Kind::Bool) least = 0, most = 1;
  if (schema.type.kind == Kind::Enum) least = 0, most = static_cast<__int128>(loaded.names->size) - 1;
  if (schema.type.kind == Kind::Date) least = -800'000, most = 3'000'000; // years with four digits
  if (rows && (lo < least || hi > most)) broken(name, "there are values that its type does not have");
  return loaded;
}

std::shared_ptr<const Strings> loadNames(const std::string& name, const Block& block) {
  const uint64_t count = checkText(name, block);
  std::vector<std::string> names;
  names.reserve(count);
  for (uint64_t i = 0; i < count; ++i) names.emplace_back(textAt(block, i));
  if (std::ranges::adjacent_find(names, std::greater_equal()) != names.end()) broken(name, "the dictionary is not in order");
  return std::make_shared<Strings>(std::move(names));
}

LoadedColumn loadText(const std::string& name, uint64_t rows, Block block) {
  if (checkText(name, block) != rows) broken(name, "there are not as many strings as rows");
  return {.data = block.data, .owners = {block.owner}};
}

// ---- Encoding ---------------------------------------------------------------------------------------

/// A column as it is stored.
struct Encoded {
  std::string name;
  ColumnSchema schema;
  std::vector<std::byte> values, names, valid; // the last two can be empty
};

uint8_t bytesFor(uint64_t largest) { return largest <= UINT8_MAX ? 1 : largest <= UINT16_MAX ? 2 : largest <= UINT32_MAX ? 4 : 8; }

/// Numbers as distances from a base, with zero for nulls.
void encodeNumbers(Encoded& e, std::span<const int64_t> numbers, const std::vector<bool>& nulls) {
  ColumnSchema& s = e.schema;
  const auto isNull = [&](size_t i) { return !nulls.empty() && nulls[i]; };
  s.nullable = std::ranges::find(nulls, true) != nulls.end();
  if (s.type.kind == Kind::Double) {
    s.bytes = sizeof(uint64_t), s.base = s.nullable ? -1 : 0;
  } else {
    int64_t lo = INT64_MAX, hi = INT64_MIN;
    for (size_t i = 0; i < numbers.size(); ++i)
      if (!isNull(i)) lo = std::min(lo, numbers[i]), hi = std::max(hi, numbers[i]);
    if (lo > hi) lo = hi = 0;
    if (lo == INT64_MIN) throw std::invalid_argument(std::format("column {}: a value does not fit", e.name));
    // Small numbers stay as they are. Large ones that are close to each other, such as dates, get smaller.
    s.base = s.nullable ? lo - 1 : lo < 0 || bytesFor(static_cast<uint64_t>(hi)) != bytesFor(static_cast<uint64_t>(hi) - static_cast<uint64_t>(lo)) ? lo : 0;
    s.bytes = bytesFor(static_cast<uint64_t>(hi) - static_cast<uint64_t>(s.base));
  }
  e.values.resize(numbers.size() * s.bytes);
  for (size_t i = 0; i < numbers.size(); ++i) {
    uint64_t bits = static_cast<uint64_t>(numbers[i]);
    if (s.type.kind == Kind::Double && std::isnan(std::bit_cast<double>(bits))) bits = std::bit_cast<uint64_t>(std::numeric_limits<double>::quiet_NaN());
    const uint64_t stored = isNull(i) ? 0 : bits - static_cast<uint64_t>(s.base);
    std::memcpy(e.values.data() + i * s.bytes, &stored, s.bytes);
  }
}

Encoded encode(const RawColumn& raw, uint64_t rows) {
  Encoded e{.name = raw.name, .schema = {.name = "", .type = raw.type, .bytes = 0, .min = 0, .max = 0, .unique = raw.unique}, .values = {}, .names = {}, .valid = {}};
  const auto isNull = [&](size_t i) { return !raw.nulls.empty() && raw.nulls[i]; };
  const auto repeated = [&] { throw std::invalid_argument(std::format("column {} is not unique", raw.name)); };
  if (raw.type.kind != Kind::Text) {
    if (raw.numbers.size() != rows) throw std::invalid_argument(std::format("column {} has a wrong number of rows", raw.name));
    if (raw.unique) {
      std::vector<int64_t> sorted;
      for (size_t i = 0; i < rows; ++i)
        if (!isNull(i)) sorted.push_back(raw.numbers[i]);
      std::ranges::sort(sorted);
      if (std::ranges::adjacent_find(sorted) != sorted.end()) repeated();
    }
    encodeNumbers(e, raw.numbers, raw.nulls);
    return e;
  }

  if (raw.strings.size() != rows) throw std::invalid_argument(std::format("column {} has a wrong number of rows", raw.name));
  std::unordered_map<std::string_view, int64_t> codes;
  for (size_t i = 0; i < rows; ++i)
    if (!isNull(i) && !codes.emplace(raw.strings[i], 0).second && raw.unique) repeated();
  // Positions in a dictionary are faster and can do more than texts.
  if (codes.size() <= 256 || (codes.size() <= kMaxNames && codes.size() <= rows / 4)) {
    std::vector<std::string_view> names;
    for (const auto& [name, code] : codes) names.push_back(name);
    std::ranges::sort(names);
    for (size_t i = 0; i < names.size(); ++i) codes[names[i]] = static_cast<int64_t>(i);
    std::vector<int64_t> numbers(rows);
    for (size_t i = 0; i < rows; ++i)
      if (!isNull(i)) numbers[i] = codes[raw.strings[i]];
    e.schema.type = {.kind = Kind::Enum};
    encodeNumbers(e, numbers, raw.nulls);
    e.names = textBlock(names);
    return e;
  }
  e.values = textBlock(raw.strings); // a null is an empty string that is not valid
  e.schema.nullable = std::ranges::find(raw.nulls, true) != raw.nulls.end();
  if (e.schema.nullable)
    for (size_t i = 0; i < rows; ++i) e.valid.push_back(std::byte{!raw.nulls[i]});
  return e;
}

/// Throws unless the columns together are different in each row.
void checkUnique(const RawTable& raw, std::span<const uint32_t> columns) {
  std::vector<uint64_t> order(raw.rows);
  std::iota(order.begin(), order.end(), 0);
  const auto compare = [&](uint64_t a, uint64_t b) {
    for (uint32_t c : columns) {
      const RawColumn& column = raw.columns[c];
      const auto sign = column.type.kind == Kind::Text ? column.strings[a] <=> column.strings[b] : std::strong_ordering(column.numbers[a] <=> column.numbers[b]);
      if (sign != 0) return sign;
    }
    return std::strong_ordering::equal;
  };
  std::ranges::sort(order, [&](uint64_t a, uint64_t b) { return compare(a, b) < 0; });
  for (uint64_t i = 1; i < order.size(); ++i)
    if (compare(order[i - 1], order[i]) == 0) throw std::invalid_argument(std::format("table {}: two rows have the same key", raw.name));
}
void check(const RawTable& raw) {
  if (raw.columns.empty()) throw std::invalid_argument("a table needs columns");
  if (raw.rows > Row::kMax) throw std::invalid_argument("a table can only have 4294967294 rows");
  std::unordered_set<std::string_view> names;
  for (const RawColumn& c : raw.columns)
    if (c.name.empty() || c.name.find('\n') != std::string::npos || !names.insert(c.name).second)
      throw std::invalid_argument(std::format("a column cannot have the name '{}', or there are two of them", c.name));
  for (const auto& columns : raw.uniques) {
    for (uint32_t c : columns)
      if (c >= raw.columns.size() || std::ranges::find(raw.columns[c].nulls, true) != raw.columns[c].nulls.end()) throw std::invalid_argument(std::format("table {}: a key cannot be null", raw.name));
    checkUnique(raw, columns);
  }
}

// ---- Tables of TPC-H ----------------------------------------------------------------------------------

/// Strings of up to 12 bytes, of which there are only few, as positions in a dictionary.
LoadedColumn loadShortStrings(const std::string& name, uint64_t rows, const Block& block) {
  const std::span values(reinterpret_cast<const ShortString*>(block.data), rows);
  if (block.size != rows * sizeof(ShortString)) broken(name, "there are not as many values as rows");
  std::vector<std::string> names;
  for (size_t i = 0; i < rows; ++i) {
    if (values[i].length > values[i].chars.size()) broken(name, "malformed string");
    const std::string_view s = values[i].view();
    if (std::ranges::find(names, s) == names.end()) names.emplace_back(s);
    if (names.size() > 256) broken(name, "there are too many different strings");
  }
  std::ranges::sort(names);
  std::vector<std::byte> codes(rows);
  for (size_t i = 0; i < rows; ++i) codes[i] = static_cast<std::byte>(std::ranges::find(names, values[i].view()) - names.begin());
  const ColumnSchema schema{.name = "", .type = {.kind = Kind::Enum}, .bytes = 1, .min = 0, .max = 0};
  return loadValues(name, schema, rows, blockOf(std::move(codes)), std::make_shared<Strings>(std::move(names)));
}

template <class T>
std::shared_ptr<const Table> openTpch(const fs::path& dir) {
  constexpr std::string_view kTable = T::kName;
  const std::string prefix = (kTable == "partsupp" ? "ps" : std::string(kTable.substr(0, 1))) + "_";
  const auto fileOf = [&](const char* column) { return dir / kTable / std::format("{}.bin", column); };
  const auto& first = std::get<0>(T::columns());
  const uint64_t rows = fs::file_size(fileOf(first.name)) / sizeof(typename std::remove_cvref_t<decltype(first)>::Storage);

  std::vector<ColumnSource> sources;
  forEachColumn<T>([&]<class L, class V>(const Column<T, L, V>& c) {
    ColumnSource s{.name = prefix + c.name, .schema = {.name = "", .type = typeOf<L>(), .bytes = sizeof(V), .min = 0, .max = 0}, .load = {}};
    const fs::path path = fileOf(c.name);
    if constexpr (std::same_as<V, ShortString>) {
      s.schema.type = {.kind = Kind::Enum}, s.schema.bytes = 1;
      s.load = [name = s.name, rows, path] { return loadShortStrings(name, rows, blockOf(path)); };
    } else if constexpr (std::same_as<V, Text>) {
      s.schema.bytes = 0;
      s.load = [name = s.name, rows, path] { return loadText(name, rows, blockOf(path)); };
    } else {
      if (s.schema.type.kind == Kind::Key) s.schema.type = typeOf<Dec<0>>(), s.schema.unique = std::same_as<L, Key<T>>;
      if (s.schema.type.kind == Kind::Balance) s.schema.type = typeOf<Dec<2>>(), s.schema.base = -Balance::kZero;
      if (s.schema.type.kind == Kind::Char) s.schema.type = {.kind = Kind::Enum, .names = characters()};
      s.load = [name = s.name, schema = s.schema, rows, path] { return loadValues(name, schema, rows, blockOf(path)); };
    }
    sources.push_back(std::move(s));
  });
  std::vector<std::vector<uint32_t>> uniques;
  if constexpr (std::same_as<T, Partsupp>) uniques = {{Partsupp::partkey.index, Partsupp::suppkey.index}};
  return std::make_shared<Table>(std::string(kTable), rows, std::move(sources), std::move(uniques));
}

// ---- Files --------------------------------------------------------------------------------------------

// A table is a directory with a file for each column and `schema.txt`, which says for example:
//
//   umbrette table 1
//   rows 1000
//   column "price" decimal(2) 4 -501 nullable unique
//   key 0 1

std::string describe(const Type& type) {
  switch (type.kind) {
  case Kind::Decimal: return std::format("decimal({})", type.scale);
  case Kind::Date: return "date";
  case Kind::Bool: return "bool";
  case Kind::Double: return "double";
  case Kind::Enum: return "names";
  case Kind::Text: return "text";
  default: throw std::invalid_argument("a table cannot have a column of this type: " + toString(type));
  }
}
std::optional<Type> typeFrom(const std::string& s) {
  unsigned scale;
  if (s == "date") return typeOf<Date>();
  if (s == "bool") return typeOf<bool>();
  if (s == "double") return typeOf<double>();
  if (s == "names") return Type{.kind = Kind::Enum};
  if (s == "text") return typeOf<Text>();
  if (std::sscanf(s.c_str(), "decimal(%2u)", &scale) == 1 && scale <= 18) return Type{.kind = Kind::Decimal, .scale = static_cast<uint8_t>(scale)};
  return {};
}

std::shared_ptr<const Table> openTable(const fs::path& dir) {
  std::ifstream in(dir / "schema.txt");
  const auto fail = [&] { throw std::runtime_error(std::format("{}: cannot read this schema", (dir / "schema.txt").string())); };
  std::string line, word;
  uint64_t rows = 0;
  if (!std::getline(in, line) || line != "umbrette table 1") fail();
  if (!(in >> word >> rows) || word != "rows" || rows > Row::kMax) fail();
  std::getline(in, line);

  std::vector<ColumnSource> sources, validities;
  std::vector<std::vector<uint32_t>> uniques;
  while (std::getline(in, line)) {
    std::istringstream words(line);
    words >> word;
    if (word == "key") {
      auto& columns = uniques.emplace_back();
      for (uint32_t c; words >> c;) columns.push_back(c);
      continue;
    }
    ColumnSource s;
    std::string type;
    unsigned bytes = 0;
    if (word != "column" || !(words >> std::quoted(s.name) >> type >> bytes >> s.schema.base) || s.name.empty()) fail();
    const auto known = typeFrom(type);
    if (!known || (known->kind == Kind::Text ? bytes != 0 : !std::has_single_bit(bytes) || bytes > 8)) fail();
    s.schema.type = *known, s.schema.bytes = static_cast<uint8_t>(bytes);
    while (words >> word) {
      if (word == "nullable") s.schema.nullable = true;
      else if (word == "unique") s.schema.unique = true;
      else fail();
    }
    const size_t number = sources.size();
    const auto path = [&](const char* what) { return dir / std::format("{}{}.bin", number, what); };
    if (known->kind == Kind::Text) {
      s.load = [name = s.name, rows, path = path("")] { return loadText(name, rows, blockOf(path)); };
      if (s.schema.nullable) {
        ColumnSource valid{.name = "", .schema = {.name = "", .type = typeOf<bool>(), .bytes = 1, .min = 0, .max = 0}, .load = {}};
        valid.load = [name = s.name, schema = valid.schema, rows, path = path(".valid")] { return loadValues(name, schema, rows, blockOf(path)); };
        s.schema.validity = static_cast<uint16_t>(validities.size()); // behind all others, whose number is not known yet
        validities.push_back(std::move(valid));
      }
    } else {
      s.load = [name = s.name, schema = s.schema, rows, path = path(""), names = path(".names")] {
        return loadValues(name, schema, rows, blockOf(path), schema.type.kind == Kind::Enum ? loadNames(name, blockOf(names)) : nullptr);
      };
    }
    sources.push_back(std::move(s));
  }
  if (sources.empty() || sources.size() + validities.size() > UINT16_MAX) fail();
  for (const auto& columns : uniques)
    for (uint32_t c : columns)
      if (c >= sources.size()) fail();
  const auto named = static_cast<uint16_t>(sources.size());
  for (ColumnSource& s : sources)
    if (s.schema.type.kind == Kind::Text && s.schema.nullable) s.schema.validity = static_cast<uint16_t>(s.schema.validity + named);
  std::ranges::move(validities, std::back_inserter(sources));
  return std::make_shared<Table>(dir.filename().string(), rows, std::move(sources), std::move(uniques));
}
} // namespace

// ---- Table --------------------------------------------------------------------------------------------

Strings::Strings(std::vector<std::string> names) : names_(std::move(names)), views_(names_.begin(), names_.end()), dictionary_{views_.data(), views_.size()} {}

const Dictionary* characters() {
  static const Strings all([] {
    std::vector<std::string> names;
    for (int c = 0; c < 256; ++c) names.emplace_back(1, static_cast<char>(c));
    return names;
  }());
  return all.dictionary();
}

uint64_t Table::nextVersion() {
  static std::atomic<uint64_t> last = 0;
  return ++last;
}

Table::Table(std::string name, uint64_t rows, std::vector<ColumnSource> columns, std::vector<std::vector<uint32_t>> uniques)
    : name_(std::move(name)), rows_(rows), uniques_([&] {
        for (uint32_t i = 0; i < columns.size(); ++i)
          if (columns[i].schema.unique && !columns[i].schema.nullable) uniques.push_back({i});
        // Nobody compares texts, but their positions.
        const auto isText = [](const ColumnSource& c) { return c.schema.type.kind == Kind::Text; };
        for (auto& set : uniques)
          for (uint32_t& c : set)
            if (isText(columns[c])) c = static_cast<uint32_t>(columns.size() + static_cast<size_t>(std::count_if(columns.begin(), columns.begin() + c, isText)));
        return std::move(uniques);
      }()) {
  const auto given = static_cast<uint32_t>(columns.size());
  const auto addNumbers = [&](bool nullable, bool unique, std::function<LoadedColumn()> load) {
    columns.push_back({.name = "", .schema = {.name = "", .type = {.kind = Kind::Enum}, .bytes = sizeof(uint32_t), .min = 0, .max = 0, .base = nullable ? -1 : 0, .nullable = nullable, .unique = unique}, .load = std::move(load)});
  };
  ranked_.resize(given);
  for (uint32_t i = 0; i < given; ++i) {
    if (columns[i].schema.type.kind != Kind::Text) continue;
    const auto column = ranked_[i] = static_cast<uint32_t>(columns.size());
    addNumbers(columns[i].schema.nullable, columns[i].schema.unique, [this, i, column] { return number(i, column, std::identity()); });
  }
  firstPart_ = static_cast<uint32_t>(columns.size());
  const bool hasTexts = firstPart_ > given;
  for (uint32_t i = 0; hasTexts && i < kMaxParts; ++i) addNumbers(false, false, {}); // for `part`
  columns_ = std::make_unique<Column[]>(columns.size());
  for (size_t i = 0; i < columns.size(); ++i) {
    columns_[i].source = std::move(columns[i]);
    schemas_.push_back(columns_[i].source.schema);
    schemas_[i].name = columns_[i].source.name.c_str();
    if (const std::string& name = columns_[i].source.name; !name.empty()) names_.emplace(name, i);
  }
  *schema_ = {name_.c_str(), schemas_};
}

std::optional<uint32_t> Table::find(std::string_view column) const {
  const auto found = names_.find(column);
  return found == names_.end() ? std::nullopt : std::optional(found->second);
}

const void* Table::load(uint32_t i) const {
  Column& c = columns_[i];
  std::call_once(c.once, [&] {
    try {
      c.loaded = c.source.load();
    } catch (const std::exception& e) {
      throw std::runtime_error(std::format("table {}: {}", name_, e.what()));
    }
    // Nobody reads the schema of a column before it is loaded, so nobody can see this happen.
    ColumnSchema& s = schemas_[i];
    s.min = c.loaded.min, s.max = c.loaded.max;
    if (s.type.kind == Kind::Enum) s.type.names = c.loaded.names;
  });
  return c.loaded.data;
}

template <class F>
LoadedColumn Table::number(uint32_t text, uint32_t into, F&& f) const {
  const auto* begins = static_cast<const uint32_t*>(load(text));
  const ColumnSchema& schema = schemas_[text];
  const auto* valid = schema.nullable ? static_cast<const uint8_t*>(load(schema.validity)) : nullptr;
  const auto at = [&](uint64_t row) { return f(std::string_view(reinterpret_cast<const char*>(begins) + begins[row], begins[row + 1] - begins[row])); };
  // Most comparisons end within the first eight characters, which are at hand.
  struct Entry {
    uint64_t prefix;
    uint32_t row;
  };
  std::vector<Entry> order;
  order.reserve(rows_);
  for (uint64_t row = 0; row < rows_; ++row) {
    if (valid && !valid[row]) continue;
    const std::string_view s = at(row);
    uint64_t prefix = 0;
    std::memcpy(&prefix, s.data(), std::min<size_t>(s.size(), sizeof(prefix)));
    order.push_back({std::byteswap(prefix), static_cast<uint32_t>(row)});
  }
  std::ranges::sort(order, [&](const Entry& a, const Entry& b) { return a.prefix != b.prefix ? a.prefix < b.prefix : at(a.row) < at(b.row); });
  std::vector<std::byte> codes(rows_ * sizeof(uint32_t));
  std::vector<std::string> names;
  for (const Entry& e : order) {
    if (names.empty() || names.back() != at(e.row)) names.emplace_back(at(e.row));
    const auto code = static_cast<uint32_t>(names.size() - 1 + schema.nullable);
    std::memcpy(codes.data() + uint64_t{e.row} * sizeof(code), &code, sizeof(code));
  }
  return loadValues(columns_[text].source.name, schemas_[into], rows_, blockOf(std::move(codes)), std::make_shared<Strings>(std::move(names)));
}

uint32_t Table::part(uint32_t text, uint32_t from, uint32_t length) const {
  const std::scoped_lock lock(partsMutex_);
  const Part part{text, from, length};
  const auto known = std::ranges::find(parts_, part);
  const uint32_t column = firstPart_ + static_cast<uint32_t>(known - parts_.begin());
  if (known != parts_.end()) return column;
  if (parts_.size() == kMaxParts) throw std::runtime_error(std::format("table {}: too many parts of strings", name_));
  const bool nullable = schemas_[text].nullable;
  schemas_[column].base = nullable ? -1 : 0, schemas_[column].nullable = nullable;
  columns_[column].source.load = [this, text, column, from, length] {
    return number(text, column, [&](std::string_view s) { return substring(s, from, length); });
  };
  load(column);
  parts_.push_back(part);
  return column;
}

namespace {
std::string withCase(std::string_view s, bool upper) {
  std::string other(s);
  for (char& c : other) {
    if (c & 0x80) throw std::runtime_error("upper and lower case are only known for ASCII so far");
    if (c >= (upper ? 'a' : 'A') && c <= (upper ? 'z' : 'Z')) c ^= 0x20;
  }
  return other;
}
} // namespace

NewStrings changed(const Dictionary& names, const StringChange& change) {
  using Change = StringChange::Kind;
  NewStrings made{.numbers = std::vector<uint32_t>(std::max<uint64_t>(names.size, 1) + 1)};
  const std::span numbers = std::span(made.numbers).subspan(1);
  if (change.to) {
    const Dictionary& to = *change.to;
    const bool few = names.size * static_cast<uint64_t>(std::bit_width(to.size)) < names.size + to.size;
    uint64_t at = 0;
    for (uint64_t i = 0; i < names.size; ++i) {
      const std::string_view s = names.at(i);
      if (few) at = to.lowerBound(s);
      else while (at < to.size && to.at(at) < s) ++at;
      const bool same = at < to.size && to.at(at) == s;
      numbers[i] = static_cast<uint32_t>(change.kind == Change::Before ? at : change.kind == Change::After ? at + same : same ? at : to.size);
    }
    made.largest = static_cast<uint32_t>(to.size);
  } else if (change.kind == Change::Length) {
    for (uint64_t i = 0; i < names.size; ++i) {
      numbers[i] = static_cast<uint32_t>(std::ranges::count_if(names.at(i), [](char c) { return (c & 0xc0) != 0x80; })); // the first bytes of characters
      made.largest = std::max(made.largest, numbers[i]);
    }
  } else {
    std::vector<std::string> all;
    for (uint64_t i = 0; i < names.size; ++i)
      all.push_back(change.kind == Change::Part ? std::string(substring(names.at(i), change.from, change.length)) : withCase(names.at(i), change.kind == Change::Upper));
    std::vector<std::string> different = all;
    std::ranges::sort(different);
    const auto rest = std::ranges::unique(different);
    different.erase(rest.begin(), rest.end());
    for (uint64_t i = 0; i < names.size; ++i) numbers[i] = static_cast<uint32_t>(std::ranges::lower_bound(different, all[i]) - different.begin());
    made.largest = static_cast<uint32_t>(std::max<size_t>(different.size(), 1) - 1);
    made.names = std::make_shared<Strings>(std::move(different));
  }
  return made;
}

std::shared_ptr<const NewStrings> Table::changed(const Dictionary& names, const StringChange& change, const std::shared_ptr<const Table>& other) const {
  {
    const std::scoped_lock lock(changesMutex_);
    // Another dictionary can have the address of one that is gone.
    std::erase_if(changes_, [](const Change& c) { return c.change.to && c.other.expired(); });
    for (const Change& c : changes_)
      if (c.names == &names && c.change == change) return c.strings;
  }
  auto strings = std::make_shared<const NewStrings>(umb::changed(names, change)); // others need not wait for that
  const std::scoped_lock lock(changesMutex_);
  changes_.push_back({&names, change, other, strings});
  return strings;
}

uint64_t Table::distinct(uint32_t column) const {
  load(column); // so that the schema is complete
  const ColumnSchema& s = schemas_[column];
  if (s.unique || s.type.kind == Kind::Text || s.type.kind == Kind::Double) return std::max<uint64_t>(rows_, 1);
  const uint64_t range = s.max - std::max<uint64_t>(s.min, s.nullable), most = std::clamp<uint64_t>(range == UINT64_MAX ? range : range + 1, 1, std::max<uint64_t>(rows_, 1));
  if (range < 1) return 1;
  const ColumnSample* const some = sample(column).get();
  if (!some || (!some->isAll && some->single * 8 > some->different)) return most; // there are many more
  return std::clamp<uint64_t>(some->different + (some->isAll ? 0 : some->single), 1, most);
}

bool Table::isClustered(uint32_t column) const {
  const auto* data = static_cast<const std::byte*>(load(column));
  const ColumnSchema& s = schemas_[column];
  if (s.type.kind == Kind::Text || s.type.kind == Kind::Double || s.bytes > 8) return false;
  std::atomic<uint8_t>& known = columns_[column].clustered;
  if (const uint8_t k = known.load(std::memory_order_relaxed)) return k == 2;
  constexpr uint64_t kSamples = 128, kNear = 64;
  uint64_t near = 0;
  const auto at = [&](uint64_t row) {
    uint64_t v = 0;
    std::memcpy(&v, data + row * s.bytes, s.bytes);
    return v;
  };
  const uint64_t n = rows_ ? std::min(rows_ - 1, kSamples) : 0;
  for (uint64_t i = 0; i < n; ++i) {
    const uint64_t row = i * ((rows_ - 1) / n), a = at(row), b = at(row + 1);
    near += std::max(a, b) - std::min(a, b) <= kNear;
  }
  const bool is = near * 16 >= n * 15;
  known.store(is ? 2 : 1, std::memory_order_relaxed); // others find the same
  return is;
}

double ColumnSample::share(size_t n, double usual) const {
  const double all = static_cast<double>(values.size()), expected = usual * all;
  if (!isAll && std::abs(static_cast<double>(n) - expected) <= 3 * std::sqrt(expected * std::max(1 - usual, 0.)) + 2) return usual;
  return std::max(static_cast<double>(n), .5) / all;
}
size_t ColumnSample::below(int64_t v, bool orSame) const {
  const __int128 kept = __int128{v} - base;
  if (kept < 0) return 0;
  const auto at = orSame ? std::ranges::upper_bound(values, static_cast<uint64_t>(kept)) : std::ranges::lower_bound(values, static_cast<uint64_t>(kept));
  return std::max(static_cast<size_t>(at - values.begin()), nulls) - nulls;
}

const std::shared_ptr<const ColumnSample>& Table::sample(uint32_t column) const {
  const auto* data = static_cast<const std::byte*>(load(column));
  const ColumnSchema& s = schemas_[column];
  Column& c = columns_[column];
  std::call_once(c.sampled, [&] {
    if (!rows_ || s.type.kind == Kind::Double || s.bytes > 8) return;
    const bool isText = s.type.kind == Kind::Text;
    const auto sample = std::make_shared<ColumnSample>();
    const uint64_t n = std::min<uint64_t>(rows_, ColumnSample::kRows);
    sample->isAll = rows_ == n, sample->base = isText ? 0 : s.base;
    sample->values.assign(n, 1);
    if (isText && s.nullable) sample->values = this->sample(s.validity)->values;
    for (uint64_t i = 0; i < n && !isText; ++i) { // not at equal distances, because values can repeat in the same way
      const uint64_t row = sample->isAll ? i : static_cast<uint64_t>(static_cast<unsigned __int128>((i + 1) * 0x9e3779b97f4a7c15) * rows_ >> 64);
      std::memcpy(&(sample->values[i] = 0), data + row * s.bytes, s.bytes);
    }
    std::ranges::sort(sample->values);
    if (s.nullable) sample->nulls = static_cast<size_t>(std::ranges::upper_bound(sample->values, 0) - sample->values.begin());
    size_t most = 0;
    for (auto at = sample->values.begin() + static_cast<ptrdiff_t>(sample->nulls); at != sample->values.end();) {
      const auto next = std::find_if(at, sample->values.end(), [&](uint64_t v) { return v != *at; });
      most = std::max(most, static_cast<size_t>(next - at));
      ++sample->different, sample->single += next - at == 1;
      at = next;
    }
    constexpr size_t kChance = 8; // so many can be the same without a reason
    if (most >= kChance && !isText) sample->mostCommon = sample->share(most);
    c.sample = sample;
  });
  return c.sample;
}

const void* PinnedTable::need(const Table& table, uint32_t column) {
  static constexpr uint64_t kNothing = 0;
  const void* data = table.load(column);
  return data ? data : &kNothing; // without rows
}
const ColumnSchema& PinnedTable::need(uint32_t column) {
  if (columns_[column]) return table_->schema().columns[column];
  columns_[column] = need(*table_, column);
  const ColumnSchema& schema = table_->schema().columns[column];
  if (schema.type.kind == Kind::Text && schema.nullable) need(schema.validity);
  return schema;
}

std::optional<uint32_t> Table::counterpart(const Table& other, uint32_t column) const {
  const ColumnSource& source = other.columns_[column].source;
  if (!source.name.empty()) return find(source.name);
  /// That of a column of texts which the other one belongs to.
  const auto text = [&](uint32_t c) {
    const auto mine = find(other.columns_[c].source.name);
    return mine && schemas_[*mine].type.kind == Kind::Text ? mine : std::nullopt;
  };
  if (column >= other.firstPart_) {
    Part part;
    {
      const std::scoped_lock lock(other.partsMutex_);
      part = other.parts_[column - other.firstPart_];
    }
    const auto mine = text(part.text);
    return mine ? std::optional(this->part(*mine, part.from, part.length)) : std::nullopt;
  }
  for (uint32_t c = 0; c < other.ranked_.size(); ++c) {
    const ColumnSchema& s = other.schemas_[c];
    if (s.type.kind != Kind::Text || (other.ranked_[c] != column && !(s.nullable && s.validity == column))) continue;
    const auto mine = text(c);
    if (!mine) return {};
    if (other.ranked_[c] == column) return ranked_[*mine];
    return schemas_[*mine].nullable ? std::optional<uint32_t>(schemas_[*mine].validity) : std::nullopt;
  }
  return {};
}

std::vector<PinnedTable::Needed> PinnedTable::needed() const {
  if (!needed_.empty()) return needed_;
  std::vector<Needed> all;
  for (uint32_t c = 0; c < columns_.size(); ++c)
    if (columns_[c]) all.push_back({c, c, table_->schema().columns[c], table_->schema().columns[c].type.names});
  return all;
}

std::optional<PinnedTable> PinnedTable::replacedBy(std::shared_ptr<const Table> table, uint64_t maxRows, std::string* why) const {
  const auto refuse = [&](std::string reason) {
    if (why) *why = std::format("table {}: {}", table_->name(), reason);
    return std::nullopt;
  };
  if (!table) return refuse("is not there any more");
  if (table->rows() > maxRows) return refuse(std::format("has {} rows, and the code works for at most {}", table->rows(), maxRows));
  PinnedTable other(table);
  other.schema_ = schema_;
  other.columns_.assign(columns_.size(), nullptr), other.largest_.assign(columns_.size(), 0);
  other.needed_ = needed();
  for (Needed& n : other.needed_) {
    const std::string name = table_->schema().columns[n.column].name;
    const auto refuseColumn = [&](std::string_view reason) { return refuse(std::format("column {} {}", name.empty() ? "of strings" : name, reason)); };
    const auto column = table->counterpart(*table_, n.column);
    if (!column) return refuseColumn("is not there any more");
    const void* data = PinnedTable::need(*table, *column);
    const ColumnSchema& was = n.schema;
    const ColumnSchema& is = table->schema().columns[*column];
    if (is.type.kind != was.type.kind || is.type.scale != was.type.scale) return refuseColumn("has another type");
    if (is.bytes != was.bytes || is.base != was.base || is.nullable != was.nullable) return refuseColumn("has another encoding");
    if (was.unique && !is.unique) return refuseColumn("is not unique any more");
    if (const Dictionary *now = is.type.names, *then = was.type.names; now != then) {
      // To make the code again takes less time than to compare more of them.
      constexpr uint32_t kMaxCompared = 4096;
      if (now->size != then->size) return refuseColumn("has other strings");
      if (now->size > kMaxCompared) return refuseColumn(std::format("has {} strings, and they could be others", now->size));
      if (!std::ranges::equal(std::span(now->names, now->size), std::span(then->names, then->size))) return refuseColumn("has other strings");
    }
    if (table->rows() && is.type.kind != Kind::Text && is.type.kind != Kind::Double) {
      // Without any value but null, there is no range.
      const bool hasValues = !is.nullable || is.max;
      if (hasValues && (is.min < was.min || is.max > was.max)) return refuseColumn("has values outside of the range that the code was made for");
      if (hasValues && was.nullable && !was.max) return refuseColumn("had only nulls");
    }
    other.columns_[n.position] = data, other.largest_[n.position] = is.max;
    n.column = *column, n.schema.type.names = is.type.names;
  }
  // The planner leaves out what follows from a promise.
  const auto positionsOf = [](const PinnedTable& t, const std::vector<uint32_t>& set) {
    std::vector<uint32_t> positions;
    for (uint32_t c : set)
      for (const Needed& n : t.needed_)
        if (n.column == c) positions.push_back(n.position);
    std::ranges::sort(positions);
    return positions;
  };
  PinnedTable before = *this;
  before.needed_ = needed();
  for (const auto& set : table_->uniques()) {
    const auto positions = positionsOf(before, set);
    if (positions.size() != set.size()) continue; // the code does not know all of them, so it cannot build on it
    if (std::ranges::none_of(table->uniques(), [&](const auto& s) { return s.size() == set.size() && positionsOf(other, s) == positions; })) return refuse("a key is not one any more");
  }
  return other;
}

const Dictionary* PinnedTable::current(const Dictionary* names) const {
  for (const Needed& n : needed_)
    if (n.names == names) return n.schema.type.names;
  return names;
}

// ---- Catalog -------------------------------------------------------------------------------------------

Catalog::Catalog(const fs::path& dir) {
  const auto tpch = [&]<class... T>(std::tuple<T...>*, std::string_view name) {
    std::shared_ptr<const Table> table;
    (void)((name == T::kName && (table = openTpch<T>(dir), true)) || ...);
    return table;
  };
  for (const auto& entry : fs::directory_iterator(dir)) {
    if (!entry.is_directory()) continue;
    if (fs::exists(entry.path() / "schema.txt")) add(openTable(entry.path()));
    else if (auto table = tpch(static_cast<TpchTables*>(nullptr), entry.path().filename().string())) add(std::move(table));
  }
}

void Catalog::add(std::shared_ptr<const Table> table) {
  const std::unique_lock lock(mutex_);
  std::string name = table->name();
  tables_.insert_or_assign(std::move(name), std::move(table));
  changes_.fetch_add(1, std::memory_order_release);
}
bool Catalog::remove(std::string_view name) {
  const std::unique_lock lock(mutex_);
  const auto it = tables_.find(name);
  if (it == tables_.end()) return false;
  tables_.erase(it);
  changes_.fetch_add(1, std::memory_order_release);
  return true;
}
std::shared_ptr<const Table> Catalog::find(std::string_view name) const {
  const std::shared_lock lock(mutex_);
  const auto it = tables_.find(name);
  return it == tables_.end() ? nullptr : it->second;
}
std::vector<std::shared_ptr<const Table>> Catalog::tables() const {
  const std::shared_lock lock(mutex_);
  std::vector<std::shared_ptr<const Table>> all;
  for (const auto& [name, table] : tables_) all.push_back(table);
  return all;
}

// ---- New tables ----------------------------------------------------------------------------------------

std::shared_ptr<const Table> makeTable(RawTable raw) {
  check(raw);
  std::vector<ColumnSource> sources, validities;
  for (RawColumn& c : raw.columns) {
    Encoded e = encode(c, raw.rows);
    c.numbers = {}, c.strings = {};
    ColumnSource s{.name = e.name, .schema = e.schema, .load = {}};
    const Block values = blockOf(std::move(e.values));
    if (e.schema.type.kind == Kind::Text) {
      if (e.schema.nullable) {
        ColumnSource valid{.name = "", .schema = {.name = "", .type = typeOf<bool>(), .bytes = 1, .min = 0, .max = 0}, .load = {}};
        valid.load = [name = e.name, schema = valid.schema, rows = raw.rows, block = blockOf(std::move(e.valid))] { return loadValues(name, schema, rows, block); };
        s.schema.validity = static_cast<uint16_t>(raw.columns.size() + validities.size());
        validities.push_back(std::move(valid));
      }
      s.load = [name = e.name, rows = raw.rows, values] { return loadText(name, rows, values); };
    } else {
      const auto names = e.schema.type.kind == Kind::Enum ? loadNames(e.name, blockOf(std::move(e.names))) : nullptr;
      s.load = [name = e.name, schema = e.schema, rows = raw.rows, values, names] { return loadValues(name, schema, rows, values, names); };
    }
    sources.push_back(std::move(s));
  }
  std::ranges::move(validities, std::back_inserter(sources));
  return std::make_shared<Table>(std::move(raw.name), raw.rows, std::move(sources), std::move(raw.uniques));
}

void writeTable(const RawTable& raw, const fs::path& dir) {
  check(raw);
  const auto isPlain = [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'; };
  if (raw.name.empty() || !std::ranges::all_of(raw.name, isPlain)) throw std::invalid_argument(std::format("the name of a table in files can only have small letters, digits and _, unlike {}", raw.name));
  const fs::path to = dir / raw.name, temporary = dir / std::format("{}.{}.tmp", raw.name, ::getpid());
  if (fs::exists(to)) throw std::invalid_argument(std::format("{} exists already", to.string()));
  fs::create_directories(temporary);
  struct Cleanup {
    const fs::path& path;
    ~Cleanup() {
      std::error_code ignored;
      fs::remove_all(path, ignored); // not there any more if all went well
    }
  } cleanup{temporary};

  const auto write = [&](const std::string& file, const auto& bytes) {
    std::ofstream out(temporary / file, std::ios::binary);
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    if (!out.flush()) throw std::runtime_error(std::format("cannot write {}", (temporary / file).string()));
  };
  std::ostringstream schema;
  schema << "umbrette table 1\nrows " << raw.rows << "\n";
  for (size_t i = 0; i < raw.columns.size(); ++i) {
    const Encoded e = encode(raw.columns[i], raw.rows);
    write(std::format("{}.bin", i), e.values);
    if (e.schema.type.kind == Kind::Enum) write(std::format("{}.names.bin", i), e.names);
    if (e.schema.type.kind == Kind::Text && e.schema.nullable) write(std::format("{}.valid.bin", i), e.valid);
    schema << "column " << std::quoted(e.name) << ' ' << describe(e.schema.type) << ' ' << unsigned{e.schema.bytes} << ' ' << e.schema.base
           << (e.schema.nullable ? " nullable" : "") << (e.schema.unique ? " unique" : "") << "\n";
  }
  for (const auto& columns : raw.uniques) {
    schema << "key";
    for (uint32_t c : columns) schema << ' ' << c;
    schema << "\n";
  }
  write("schema.txt", schema.view());
  fs::rename(temporary, to);
}

} // namespace umb

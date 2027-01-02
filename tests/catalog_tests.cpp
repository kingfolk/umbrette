// Tables that are made while the program runs: what goes in has to come out, also from files, and broken files are found.
#include <unistd.h>

#include <bit>
#include <cmath>
#include <cstring>
#include <fstream>
#include <random>
#include <thread>

#include "check.h"
#include "umb/catalog.h"
#include "umb/like.h"

using namespace umb;

namespace {
using Kind = Type::Kind;
namespace fs = std::filesystem;

/// A directory that goes away again.
struct Directory {
  fs::path path = fs::temp_directory_path() / std::format("umbrette-tests-{}", ::getpid());
  Directory() { fs::create_directories(path); }
  ~Directory() {
    std::error_code ignored;
    fs::remove_all(path, ignored);
  }
};

/// The value that a row has according to the schema.
std::string valueAt(PinnedTable& table, uint32_t column, uint64_t row) {
  const ColumnSchema& s = table.need(column);
  const TableData data = table.data();
  const auto* bytes = static_cast<const std::byte*>(data.columns[column]);
  if (s.type.kind == Kind::Text) {
    if (s.nullable && !static_cast<const uint8_t*>(data.columns[s.validity])[row]) return "null";
    uint32_t begin, end;
    std::memcpy(&begin, bytes + row * 4, 4), std::memcpy(&end, bytes + row * 4 + 4, 4);
    return "'" + std::string(reinterpret_cast<const char*>(bytes) + begin, end - begin) + "'";
  }
  uint64_t stored = 0;
  std::memcpy(&stored, bytes + row * s.bytes, s.bytes);
  if (s.nullable && !stored) return "null";
  if (s.type.kind != Kind::Double) check(stored >= s.min && stored <= s.max, std::format("{} is in the range of {}", stored, s.name));
  const auto value = static_cast<int64_t>(stored + static_cast<uint64_t>(s.base));
  return s.type.kind == Kind::Enum ? "'" + std::string(s.type.names->at(static_cast<uint64_t>(value))) + "'" : std::to_string(value);
}
std::string valueOf(const RawColumn& c, uint64_t row) {
  if (!c.nulls.empty() && c.nulls[row]) return "null";
  return c.type.kind == Kind::Text ? "'" + c.strings[row] + "'" : std::to_string(c.numbers[row]);
}

/// Those that were there when the table was made. Behind them are those that it makes from texts.
uint32_t givenColumns(const Table& t) {
  uint32_t n = t.columns();
  for (uint32_t c = 0; c < n; ++c)
    if (t.schema().columns[c].type.kind == Kind::Text) n = std::min(n, t.ranked(c));
  return n;
}

/// Positions and parts of texts stand for the right strings, and the positions have their order.
void checkTexts(const std::shared_ptr<const Table>& table, const RawTable& raw) {
  PinnedTable mine(table);
  for (uint32_t i = 0; i < raw.columns.size(); ++i) {
    const uint32_t c = *table->find(raw.columns[i].name);
    if (table->schema().columns[c].type.kind != Kind::Text) continue;
    const uint32_t ranked = table->ranked(c), part = table->part(c, 1, 2);
    check(table->part(c, 1, 2) == part && table->part(c, 2, 1) != part, "a part of texts is made once");
    bool same = true;
    for (uint64_t row = 0; row < raw.rows; ++row) {
      const std::string want = valueOf(raw.columns[i], row);
      same &= valueAt(mine, ranked, row) == want;
      same &= valueAt(mine, part, row) == (want == "null" ? want : "'" + std::string(substring(raw.columns[i].strings[row], 1, 2)) + "'");
    }
    check(same, std::format("positions and parts of the texts in {}", raw.columns[i].name));
  }
}

RawTable randomTable(std::mt19937_64& rng, uint64_t rows) {
  RawTable t{.name = "t", .rows = rows, .columns = {}, .uniques = {}};
  const auto add = [&](const char* name, Type type, unsigned nulls, auto&& value) {
    RawColumn c{.name = name, .type = type, .numbers = {}, .strings = {}, .nulls = {}};
    for (uint64_t i = 0; i < rows; ++i) {
      const bool null = nulls && rng() % nulls == 0;
      if (nulls) c.nulls.push_back(null);
      if constexpr (std::convertible_to<decltype(value()), std::string>) c.strings.push_back(null ? "" : value());
      else c.numbers.push_back(null ? 0 : value());
    }
    t.columns.push_back(std::move(c));
  };
  const auto within = [&](int64_t lo, int64_t hi) { return [&rng, lo, hi] { return static_cast<int64_t>(static_cast<uint64_t>(lo) + rng() % (static_cast<uint64_t>(hi) - static_cast<uint64_t>(lo) + 1)); }; };
  const Type decimal{.kind = Kind::Decimal, .scale = 2};
  add("small", decimal, 0, within(0, 9));
  add("negative", decimal, 3, within(-300, 300));
  add("far", decimal, 0, within(1'000'000'000'000, 1'000'000'000'200));
  add("wide", decimal, 2, within(-INT64_MAX, INT64_MAX));
  add("day", typeOf<Date>(), 4, within(-9000, -8800));
  add("flag", typeOf<bool>(), 2, within(0, 1));
  add("real", typeOf<double>(), 5, [&] { return std::bit_cast<int64_t>(static_cast<double>(static_cast<int64_t>(rng() % 2001) - 1000) / 7); });
  add("nothing", decimal, 1, within(0, 0));
  add("few", typeOf<Text>(), 3, [&] { return std::string(rng() % 3, 'x'); });
  add("many", typeOf<Text>(), 4, [&] { return std::to_string(rng()); });
  add("all", typeOf<Text>(), 0, [&] { return std::to_string(rng()) + "ä"; });
  return t;
}
} // namespace

/// What a planner can learn from some rows.
void testSamples() {
  RawTable raw{.name = "t", .rows = 20'000, .columns = {}};
  const auto add = [&](const char* name, auto&& valueOf, auto&& isNull) {
    RawColumn c{.name = name, .type = typeOf<Dec<0>>()};
    for (uint64_t row = 0; row < raw.rows; ++row) c.numbers.push_back(valueOf(row)), c.nulls.push_back(isNull(row));
    raw.columns.push_back(std::move(c));
  };
  const auto never = [](uint64_t) { return false; };
  add("skewed", [](uint64_t row) { return static_cast<int64_t>(row % 2 ? 1'000'000 : row * 7919 % 20'000); }, never);
  add("nulls", [](uint64_t row) { return static_cast<int64_t>(row % 3000) - 100; }, [](uint64_t row) { return row % 4 != 0; });
  add("far", [](uint64_t row) { return static_cast<int64_t>(row * 31 % 5) * 1'000'000; }, never);
  add("same", [](uint64_t) { return int64_t{5}; }, never);
  add("empty", [](uint64_t) { return int64_t{0}; }, [](uint64_t) { return true; });
  const auto table = makeTable(raw);
  const auto of = [&](const char* name) { return *table->find(name); };
  for (uint32_t c = 0; c < table->columns(); ++c) {
    const auto sample = table->sample(c);
    check(sample->values.size() == ColumnSample::kRows && std::ranges::is_sorted(sample->values) && sample == table->sample(c), "the sample is made once");
  }
  const auto near = [](double a, double b) { return std::abs(a - b) < .07; };
  check(near(table->sample(of("skewed"))->mostCommon, .5) && !table->sample(of("nulls"))->mostCommon && near(table->sample(of("far"))->mostCommon, .2), "only a value that stands out is common");
  check(table->sample(of("same"))->mostCommon == 1 && !table->sample(of("empty"))->mostCommon, "all rows, and none");
  const ColumnSample& nulls = *table->sample(of("nulls"));
  check(near(nulls.share(nulls.nulls), .75) && nulls.below(-100, false) == 0 && nulls.below(3000, true) == nulls.count() && nulls.below(-101, true) == 0, "nulls are no values");
  check(near(nulls.share(nulls.below(1400, false), .125), .125) && nulls.share(0, .5) < .001, "a sample counts if it contradicts what is usual");
  check(table->distinct(of("far")) == 5 && table->distinct(of("same")) == 1 && table->distinct(of("empty")) == 1, "few values, also if they are far from each other");
  check(table->distinct(of("skewed")) == 20'000, "a sample does not have all of many values");
}

/// Strings that change their numbers, and those that become others.
void testChangedStrings() {
  using enum StringChange::Kind;
  const auto tableOf = [](std::vector<std::string> strings) {
    RawTable raw{.name = "t", .rows = strings.size() * 8, .columns = {{.name = "s", .type = {.kind = Kind::Text}}}};
    for (int i = 0; i < 8; ++i) raw.columns[0].strings.insert(raw.columns[0].strings.end(), strings.begin(), strings.end());
    return makeTable(raw);
  };
  const auto namesOf = [](const Table& t) -> const Dictionary& { return *(t.load(0), t.schema().columns[0].type.names); };
  auto first = tableOf({"b", "d", "D", "é"});
  auto other = tableOf({"a", "b", "c", "é", "z"});
  const Dictionary &names = namesOf(*first), &to = namesOf(*other);
  const auto numbers = [&](const StringChange& change) { // in the order of the strings: D, b, d, é
    const NewStrings strings = umb::changed(names, change);
    check(strings.numbers.size() == names.size + 1 && std::ranges::max(strings.numbers) <= strings.largest, "one for each string and for null");
    return std::vector(strings.numbers.begin() + 1, strings.numbers.end());
  };
  check(numbers({.kind = Same, .to = &to}) == std::vector<uint32_t>{5, 1, 5, 4}, "the same string, or none");
  check(numbers({.kind = Before, .to = &to}) == std::vector<uint32_t>{0, 1, 3, 4}, "how many are less, in the order of their bytes");
  check(numbers({.kind = After, .to = &to}) == std::vector<uint32_t>{0, 2, 3, 5}, "or the same");
  check(numbers({.kind = Length}) == std::vector<uint32_t>{1, 1, 1, 1}, "characters, not bytes");
  checkThrows<std::runtime_error>([&] { umb::changed(names, {.kind = Lower}); }, "a letter that is not ASCII");
  const NewStrings upper = umb::changed(to, {.kind = Part, .from = 0, .length = 0});
  check(upper.names && upper.names->dictionary()->size == 1 && upper.largest == 0, "all strings can become the same one");

  // A table keeps them as long as the other one is there.
  const StringChange change{.kind = Same, .to = &to};
  const auto made = first->changed(names, change, other);
  check(made == first->changed(names, change, other) && made != first->changed(names, {.kind = Before, .to = &to}, other), "each is made once");
  other.reset();
  other = tableOf({"x", "y"});
  check(first->changed(names, {.kind = Same, .to = &namesOf(*other)}, other)->numbers[1] == 2, "nobody gets what was made for a table that is gone");
}

void testCatalog() {
  testSamples();
  testChangedStrings();
  const Directory directory;
  std::mt19937_64 rng(1);
  for (const uint64_t rows : {0, 1, 7, 300, 5000}) {
    const RawTable raw = randomTable(rng, rows);
    const fs::path dir = directory.path / std::to_string(rows);
    writeTable(raw, dir);
    const Catalog catalog(dir);
    for (const auto& table : {makeTable(raw), catalog.find("t")}) {
      check(table && table->rows() == rows && !table->find("") && !table->find("x"), "the table is there");
      PinnedTable pinned(table);
      for (const RawColumn& c : raw.columns) {
        const auto number = table->find(c.name);
        check(number.has_value(), c.name + " is there");
        if (!number) continue;
        bool same = true;
        for (uint64_t row = 0; row < rows; ++row) same &= valueAt(pinned, *number, row) == valueOf(c, row);
        check(same, std::format("{} of {} rows comes back", c.name, rows));
        check(table->distinct(*number) >= 1, "there is some value");
      }
      checkTexts(table, raw);
      if (rows == 5000) {
        const auto schema = [&](const char* name) { return pinned.need(*table->find(name)); };
        check(schema("small").bytes == 1 && schema("small").base == 0 && !schema("small").nullable, "small numbers take one byte");
        check(schema("far").bytes == 1 && schema("day").bytes == 1, "so do large numbers that are close to each other");
        check(schema("few").type.kind == Kind::Enum && schema("few").type.names->size == 3 && schema("many").type.kind == Kind::Text, "few strings have a dictionary");
      }
    }
    checkThrows<std::invalid_argument>([&] { writeTable(raw, dir); }, "a table that exists already");
  }

  check(substring("aäbc", 1, 2) == "äb" && substring("aä", 1, 9) == "ä" && substring("aä", 2, 1).empty() && substring("ab", 0, 0).empty() && substring("", 3, 1).empty(), "parts are counted in characters");

  // Keys.
  const Type number{.kind = Kind::Decimal};
  RawTable keys{.name = "k", .rows = 4, .columns = {{.name = "a", .type = number, .numbers = {1, 1, 2, 2}}, {.name = "b", .type = number, .numbers = {1, 2, 1, 2}}, {.name = "c", .type = number, .unique = true, .numbers = {4, 3, 2, 1}}}, .uniques = {{0, 1}}};
  check(makeTable(keys)->uniques().size() == 2, "two keys");
  keys.uniques.push_back({0});
  checkThrows<std::invalid_argument>([&] { makeTable(keys); }, "a key that is not one");
  keys.uniques.pop_back();
  keys.columns[2].numbers[0] = 1;
  checkThrows<std::invalid_argument>([&] { makeTable(keys); }, "a column that is not unique");

  // Each version is another table, and a query keeps the one that it has.
  Catalog catalog;
  catalog.add(makeTable(randomTable(rng, 10)));
  const auto first = catalog.find("t");
  PinnedTable pinned(first);
  catalog.add(makeTable(randomTable(rng, 20)));
  check(catalog.find("t")->version() != first->version() && catalog.find("t")->rows() == 20 && pinned.data().rows == 10, "a new version");
  check(catalog.remove("t") && !catalog.remove("t") && !catalog.find("t"), "the table is gone");

  // Many threads need a column for the first time.
  for (int i = 0; i < 20; ++i) {
    const auto table = makeTable(randomTable(rng, 1000));
    std::atomic<uint64_t> sum = 0;
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t)
      threads.emplace_back([&] {
        PinnedTable mine(table);
        for (uint32_t c = 0; c < givenColumns(*table); ++c) sum += mine.need(c).max + reinterpret_cast<uintptr_t>(mine.data().columns[c]);
      });
    for (std::thread& t : threads) t.join();
    PinnedTable mine(table);
    uint64_t one = 0;
    for (uint32_t c = 0; c < givenColumns(*table); ++c) one += mine.need(c).max + reinterpret_cast<uintptr_t>(mine.data().columns[c]);
    check(sum == 4 * one, "all threads see the same column");
  }

  // Files that somebody has changed.
  const auto spoil = [&](const char* file, auto&& change) {
    const fs::path dir = directory.path / "spoiled";
    fs::remove_all(dir);
    fs::copy(directory.path / "5000", dir, fs::copy_options::recursive);
    std::string content;
    {
      std::ifstream in(dir / "t" / file, std::ios::binary);
      content.assign(std::istreambuf_iterator<char>(in), {});
    }
    change(content);
    std::ofstream(dir / "t" / file, std::ios::binary) << content;
    checkThrows<std::runtime_error>([&] {
      const Catalog spoiled(dir);
      PinnedTable t(spoiled.find("t"));
      for (uint32_t c = 0; c < givenColumns(*t.table()); ++c) t.need(c);
    }, std::string("a changed ") + file);
  };
  for (const char* file : {"0.bin", "9.bin", "8.names.bin", "9.valid.bin", "3.bin"}) {
    spoil(file, [](std::string& s) { s.pop_back(); });
    spoil(file, [](std::string& s) { s.clear(); });
  }
  spoil("8.bin", [](std::string& s) { s[5] = 77; });
  spoil("5.bin", [](std::string& s) { s[5] = 3; });
  spoil("9.bin", [](std::string& s) { s[6] = 99; });
  spoil("8.names.bin", [](std::string& s) { std::swap(s[s.size() - 17], s[s.size() - 18]), s[4] = s[8]; });
  spoil("schema.txt", [](std::string& s) { s.insert(s.find("decimal"), "un"); });
  spoil("schema.txt", [](std::string& s) { s += "key 50\n"; });
  spoil("schema.txt", [](std::string& s) { s = ""; });
}

#pragma once
// Tables with schemas that the program reads when it starts, and where a query finds them by name.
//
// A Table never changes. Whoever wants another one makes a new one and puts it in the catalog in place of the old one,
// which lives on for as long as some query uses it. Columns are mapped, checked and measured when somebody needs them
// for the first time, and then stay for all later queries.
#include <atomic>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "umb/type.h"

namespace umb {

/// A dictionary with strings of its own.
class Strings {
public:
  /// Takes them in ascending order, without equal ones.
  explicit Strings(std::vector<std::string> names);
  Strings(const Strings&) = delete;
  const Dictionary* dictionary() const { return &dictionary_; }

private:
  std::vector<std::string> names_;
  std::vector<std::string_view> views_;
  Dictionary dictionary_;
};

/// All strings of one character, in the order of their codes. So a character is its position here.
const Dictionary* characters();

/// What a column is when it is there.
struct LoadedColumn {
  const void* data = nullptr;
  uint64_t min = 0, max = 0;         // of what is kept, apart from nulls, if there are any values
  const Dictionary* names = nullptr; // if the type is a dictionary
  std::vector<std::shared_ptr<const void>> owners; // of the data and the names
};
/// What the strings of a dictionary become, for columns with positions in it.
struct NewStrings {
  std::vector<uint32_t> numbers;        // one for null, which means nothing, and one for each string
  uint32_t largest = 0;                 // that there can be
  std::shared_ptr<const Strings> names; // if the numbers are positions in it
};
/// Which of these it is.
struct StringChange {
  enum class Kind : uint8_t {
    Same,   // the position of the same string in `to`, or that behind the last one
    Before, // how many strings in `to` are less
    After,  // how many in `to` are less or the same
    Length, // in characters
    Lower,  // throws std::runtime_error if there are characters apart from ASCII
    Upper,
    Part, // `length` characters from position `from` on
  };
  Kind kind;
  const Dictionary* to = nullptr;
  uint32_t from = 0, length = 0;
  bool operator==(const StringChange&) const = default;
};
NewStrings changed(const Dictionary& names, const StringChange& change);

/// What a column has in kRows of its rows, or in all if there are not more.
struct ColumnSample {
  static constexpr uint32_t kRows = 1024;
  std::vector<uint64_t> values; // as the column keeps them, sorted. Nulls are zeros, so they come first. For a text there are only ones, and zeros for nulls
  int64_t base = 0;             // of the column
  size_t nulls = 0;
  uint32_t different = 0, single = 0; // values apart from null, and how many of them are there only once
  double mostCommon = 0;              // the share of the most common value apart from null, or zero if none stands out
  bool isAll = false;

  double share(size_t n) const { return static_cast<double>(n) / static_cast<double>(values.size()); }
  /// The share of all rows that pass a condition if `n` of these do, and `usual` is the share without skew. Both agree if
  /// the difference can be chance, and then the latter says more.
  double share(size_t n, double usual) const;
  /// How many values there are that are less, or also those that are the same. Without nulls.
  size_t below(int64_t v, bool orSame) const;
  size_t count() const { return values.size() - nulls; }
};

/// A column that is made or mapped when it is needed.
struct ColumnSource {
  std::string name;    // empty if it only belongs to another column
  ColumnSchema schema; // without a name; min and max are filled in later, and so is the dictionary
  std::function<LoadedColumn()> load;
};

class Table {
public:
  /// `uniques` are sets of columns that have different values in each row. They are promises: whoever builds on them has
  /// to check them, as a HashBuild does.
  Table(std::string name, uint64_t rows, std::vector<ColumnSource> columns, std::vector<std::vector<uint32_t>> uniques = {});
  Table(const Table&) = delete;

  const std::string& name() const { return name_; }
  uint64_t rows() const { return rows_; }
  /// Every table has another one.
  uint64_t version() const { return version_; }
  const TableSchema& schema() const { return *schema_; }
  /// The same object, which stays when the table is gone. But then only its address says something.
  std::shared_ptr<const TableSchema> identity() const { return schema_; }
  /// Also those without a name, which belong to other columns.
  uint32_t columns() const { return static_cast<uint32_t>(schemas_.size()); }
  std::optional<uint32_t> find(std::string_view column) const;
  /// For a column of texts: another one without a name, with the positions of these texts in a dictionary of all of them.
  /// Those can be compared and grouped. It is made when somebody loads it, which takes time.
  uint32_t ranked(uint32_t text) const { return ranked_[text]; }
  /// A column of texts again, but without a name and with only `length` characters from position `from` on, counted from
  /// 0. They are in a dictionary. The first call makes it, which takes time. Throws std::runtime_error if that is not
  /// possible, also if there are too many such columns already.
  uint32_t part(uint32_t text, uint32_t from, uint32_t length) const;
  /// The same as `changed` for a dictionary of this table. It is only made once, as long as `other` exists, which is the
  /// table that change.to belongs to.
  std::shared_ptr<const NewStrings> changed(const Dictionary& names, const StringChange& change, const std::shared_ptr<const Table>& other = nullptr) const;
  std::span<const std::vector<uint32_t>> uniques() const { return uniques_; }
  /// The column here that is made in the same way as one of another table: the one with the same name, or if that has no
  /// name, what belongs to the one with the same name. Can take time, like `part`.
  std::optional<uint32_t> counterpart(const Table& other, uint32_t column) const;

  /// The column as it is in memory. Loads it if nobody has needed it before, also while other threads do so. Throws
  /// std::runtime_error if its values are not what the schema says. The schema of a column is complete only afterwards.
  const void* load(uint32_t column) const;
  /// About how many different values the column has. If a sample has most of them several times, there are probably only some
  /// rare ones more, and else probably not much less.
  uint64_t distinct(uint32_t column) const;
  /// Whether neighboring rows mostly have values that are close to each other, such as in a table that is sorted by them.
  /// Looks only at some rows.
  bool isClustered(uint32_t column) const;
  /// Null for doubles and if there are no rows. The first call makes it.
  const std::shared_ptr<const ColumnSample>& sample(uint32_t column) const;

private:
  struct Column {
    ColumnSource source;
    std::once_flag once;
    LoadedColumn loaded;
    std::atomic<uint8_t> clustered = 0; // 1 if not, 2 if so, and 0 if nobody has asked yet
    std::once_flag sampled;
    std::shared_ptr<const ColumnSample> sample;
  };
  static uint64_t nextVersion();
  /// Positions of the texts that f makes of those in a column, in a dictionary of all of them.
  template <class F>
  LoadedColumn number(uint32_t text, uint32_t into, F&& f) const;

  const std::string name_;
  const uint64_t rows_;
  const uint64_t version_ = nextVersion();
  std::unique_ptr<Column[]> columns_;
  std::unordered_map<std::string_view, uint32_t> names_; // those of columns_
  std::vector<uint32_t> ranked_;                         // for each column
  static constexpr uint32_t kMaxParts = 16;
  struct Part {
    uint32_t text, from, length;
    bool operator==(const Part&) const = default;
  };
  uint32_t firstPart_ = 0; // the column of parts_[0]
  mutable std::mutex partsMutex_;
  mutable std::vector<Part> parts_;
  struct Change {
    const Dictionary* names;
    StringChange change;
    std::weak_ptr<const Table> other;
    std::shared_ptr<const NewStrings> strings;
  };
  mutable std::mutex changesMutex_;
  mutable std::vector<Change> changes_;
  mutable std::vector<ColumnSchema> schemas_;
  const std::shared_ptr<TableSchema> schema_ = std::make_shared<TableSchema>();
  const std::vector<std::vector<uint32_t>> uniques_;
};

/// A table as a query sees it, with the columns that it needs. They stay where they are while this exists.
class PinnedTable {
public:
  explicit PinnedTable(std::shared_ptr<const Table> table) : table_(std::move(table)), schema_(table_->identity()), columns_(table_->columns()) {}
  const std::shared_ptr<const Table>& table() const { return table_; }
  const ColumnSchema& need(uint32_t column);
  bool has(uint32_t column) const { return columns_[column]; }
  TableData data() const { return {columns_.data(), table_->rows(), schema_.get(), largest_.empty() ? nullptr : largest_.data()}; }

  /// Another table for code that was made for this one, with its columns where the code expects them. Nothing if the
  /// code could be wrong for it, and then `why` gets the reason. So the columns that it needs have to be there, with the
  /// same encodings and strings, without values outside of the ranges that they had when the code was made, and with the
  /// same promises. And there cannot be more than `maxRows` rows. Very many strings are not compared, and count as others.
  std::optional<PinnedTable> replacedBy(std::shared_ptr<const Table> table, uint64_t maxRows, std::string* why = nullptr) const;
  /// The dictionary that has taken the place of one from the first table, or the same.
  const Dictionary* current(const Dictionary* names) const;

private:
  /// What the code knows about a column.
  struct Needed {
    uint32_t position, column; // for the code, and in table_
    ColumnSchema schema;       // with the first range
    const Dictionary* names;   // the first one
  };
  std::vector<Needed> needed() const;
  static const void* need(const Table& table, uint32_t column); // never null

  std::shared_ptr<const Table> table_;
  std::shared_ptr<const TableSchema> schema_; // of the first table
  std::vector<const void*> columns_;
  // If this is not the first one:
  std::vector<Needed> needed_;
  std::vector<uint64_t> largest_; // for each of columns_
};

/// Can be used by several threads.
class Catalog {
public:
  Catalog() = default;
  /// With all tables in the directory: those that `writeTable` has made, and those of TPC-H that `umbrette import` has made.
  explicit Catalog(const std::filesystem::path& dir);

  /// Takes the place of a table with the same name.
  void add(std::shared_ptr<const Table> table);
  /// Returns whether there was one.
  bool remove(std::string_view name);
  /// Null if there is none.
  std::shared_ptr<const Table> find(std::string_view name) const;
  std::vector<std::shared_ptr<const Table>> tables() const;
  /// How often a table was added or removed so far. Whoever asks before looking at the tables can tell later whether
  /// they are still the same.
  uint64_t changes() const { return changes_.load(std::memory_order_acquire); }

private:
  std::atomic<uint64_t> changes_ = 0;
  mutable std::shared_mutex mutex_;
  std::map<std::string, std::shared_ptr<const Table>, std::less<>> tables_;
};

/// The columns of a table before they are encoded. All have the same number of rows.
struct RawColumn {
  std::string name;
  Type type; // Decimal, Date, Bool, Double or Text
  bool unique = false;
  std::vector<int64_t> numbers;     // as the type has them; of a double its bits
  std::vector<std::string> strings; // instead, for Text
  std::vector<bool> nulls;          // empty if there are none
};
struct RawTable {
  std::string name;
  uint64_t rows = 0;
  std::vector<RawColumn> columns;
  std::vector<std::vector<uint32_t>> uniques; // of several columns each
};
/// Chooses encodings: as few bytes as the values need, and numbers in place of strings if there are few different ones.
/// Throws std::invalid_argument if a column is not unique although it says so.
std::shared_ptr<const Table> makeTable(RawTable raw);
/// The same in files, in the directory <dir>/<name>, which must not exist.
void writeTable(const RawTable& raw, const std::filesystem::path& dir);

} // namespace umb

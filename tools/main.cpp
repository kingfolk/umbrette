// umbrette command line: imports TPC-H columns, runs queries and measures them.
#include <algorithm>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <functional>
#include <future>
#include <iostream>
#include <optional>
#include <print>
#include <ranges>
#include <string_view>
#include <thread>
#include <vector>

#include "queries/program.h"
#include "queries/q6.h"
#include "queries/tiny.h"
#include "sql/cache.h"
#include "sql/csv.h"
#include "sql/sql.h"

#if defined(__APPLE__)
#include <pthread.h>
#include <time.h>
#endif

using namespace umb;

namespace {

uint64_t nowNs() {
#if defined(__APPLE__)
  return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
#else
  return static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
#endif
}

/// Asks macOS to keep this thread, and pools that it makes, on the performance cores.
void preferPerformanceCores() {
#if defined(__APPLE__)
  pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
}

double percentile(std::vector<uint64_t>& v, double p) {
  std::ranges::sort(v);
  return static_cast<double>(v[static_cast<size_t>(p * static_cast<double>(v.size() - 1))]);
}

/// One column that is being imported. Writes to a temporary file, which `finish` renames.
template <class C>
class ColumnWriter {
  static constexpr bool kText = std::same_as<typename C::Logical, Text>;

public:
  ColumnWriter(const std::filesystem::path& dir, const C& column)
      : column_(column), path_(dir / std::format("{}.bin", column.name)), file_(create(temporary(".tmp"))) {}

  /// Returns whether the value is valid.
  bool add(std::string_view field) {
    if constexpr (kText) {
      if (field.size() < column_.minLength) return false;
      begins_.push_back(begins_.back() + field.size());
      write(field.data(), field.size());
    } else {
      typename C::Storage value{};
      if constexpr (std::same_as<typename C::Storage, ShortString>) {
        value = field; // throws if it is too long
        if (field.empty()) return false;
      } else if constexpr (std::same_as<typename C::Logical, Char>) {
        if (field.size() != 1) return false;
        value = static_cast<uint8_t>(field[0]);
        if (value < column_.min || value > column_.max) return false;
      } else if constexpr (requires { C::Logical::at(0).view(); }) {
        value = static_cast<typename C::Storage>(typename C::Logical(field).raw); // throws if it is unknown
      } else {
        const auto parsed = std::from_chars(field.data(), field.data() + field.size(), value);
        if (parsed.ec != std::errc{} || parsed.ptr != field.data() + field.size() || value < column_.min || value > column_.max) return false;
      }
      write(&value, sizeof value);
    }
    return true;
  }

  void finish() {
    flush();
    file_.close();
    if constexpr (kText) { // the positions come first, and they are known only now
      const uint64_t header = begins_.size() * sizeof(uint32_t);
      if (header + begins_.back() > UINT32_MAX) throw std::runtime_error(std::format("{}: more than 4 GiB of text", column_.name));
      std::ofstream whole = create(temporary(".whole"));
      for (uint64_t begin : begins_) {
        const auto position = static_cast<uint32_t>(header + begin);
        whole.write(reinterpret_cast<const char*>(&position), sizeof position);
      }
      if (begins_.back()) whole << std::ifstream(temporary(".tmp"), std::ios::binary).rdbuf();
      whole.write(std::array<char, kTextPadding>{}.data(), kTextPadding);
      whole.close();
      std::filesystem::rename(temporary(".whole"), temporary(".tmp"));
    }
    std::filesystem::rename(temporary(".tmp"), path_);
  }

private:
  static std::ofstream create(const std::filesystem::path& path) {
    std::ofstream file;
    file.exceptions(std::ios::failbit | std::ios::badbit);
    file.open(path, std::ios::binary);
    return file;
  }
  std::filesystem::path temporary(const char* suffix) const { return path_.string() + suffix; }
  void write(const void* data, size_t bytes) {
    buffer_.append(static_cast<const char*>(data), bytes);
    if (buffer_.size() >= 1 << 20) flush();
  }
  void flush() {
    file_.write(buffer_.data(), static_cast<std::streamsize>(buffer_.size()));
    buffer_.clear();
  }
  C column_;
  std::filesystem::path path_;
  std::ofstream file_;
  std::string buffer_;
  std::vector<uint64_t> begins_{0};
};

/// Reads lines with one value per schema column, separated by '|' and perhaps in quotes, from stdin into
/// `<dir>/<table>/<column>.bin`.
template <class Table>
void importTable(const std::filesystem::path& root) {
  const auto dir = root / Table::kName;
  std::filesystem::create_directories(dir);
  auto writers = std::apply([&](const auto&... c) { return std::tuple{ColumnWriter(dir, c)...}; }, Table::columns());
  std::ios::sync_with_stdio(false);
  uint64_t rows = 0;
  for (std::string line; std::getline(std::cin, line); ++rows) {
    std::string_view rest = line;
    bool more = true;
    const auto add = [&](auto& writer) {
      const bool quoted = rest.starts_with('"');
      if (quoted) rest.remove_prefix(1);
      const size_t end = rest.find(quoted ? '"' : '|');
      bool ok = more && (!quoted || end != rest.npos) && writer.add(rest.substr(0, end));
      rest = end == rest.npos ? std::string_view() : rest.substr(end + quoted);
      more = rest.starts_with('|');
      ok &= more || rest.empty();
      if (more) rest.remove_prefix(1);
      if (!ok) throw std::runtime_error(std::format("row {}: bad value in '{}'", rows + 1, line));
    };
    std::apply([&](auto&... w) { (add(w), ...); }, writers);
    if (more) throw std::runtime_error(std::format("row {}: too many values in '{}'", rows + 1, line));
  }
  if (!rows) throw std::runtime_error("no input rows");
  std::apply([](auto&... w) { (w.finish(), ...); }, writers);
  std::println("imported {} rows into {}", rows, dir.string());
}

template <class... Tables>
bool importAnyOf(std::string_view table, const std::filesystem::path& dir) {
  return ((table == Tables::kName && (importTable<Tables>(dir), true)) || ...);
}

/// Prints the query in SQL with every parameter set, as input for the DuckDB shell.
void printSql(const Query& query) {
  for (size_t set = 0; set < query.parameterSets; ++set) std::println(".print set {}{};", set, query.sql(set));
}

/// Prints the result for every parameter set, to compare with DuckDB. All strategies, with one and with
/// several workers, and the C++ reference if there is one have to agree.
void sweep(const Query& query, const Tpch& tables) {
  std::vector<std::string> output(query.parameterSets);
  std::atomic<size_t> next = 0;
  WorkerPool pool; // whoever finds it busy works alone
  const auto work = [&] {
    Compiler compiler;
    for (size_t set; (set = next++) < query.parameterSets;) {
      std::optional<Lines> want;
      if (query.reference) want = query.reference(tables, set);
      for (Strategy s : kStrategies) {
        const auto compiled = query.compile(compiler, tables, s, set);
        for (WorkerPool* p : {&WorkerPool::serial(), &pool}) {
          Lines got = compiled->run(*p);
          if (!want) want = std::move(got);
          else if (got != *want) throw std::runtime_error(std::format("set {}: strategy {} has another result", set, name(s)));
        }
      }
      output[set] = std::format("set {}\n", set);
      for (const std::string& line : *want) output[set] += line + '\n';
    }
  };
  std::array<std::future<void>, 4> workers;
  for (auto& w : workers) w = std::async(std::launch::async, work);
  for (auto& w : workers) w.get();
  for (const std::string& text : output) std::print("{}", text);
}

/// Prints the IR and the machine code of all pipelines as an assembler source file.
void dump(const Query& query, Strategy strategy) {
  // Tables of scale factor 1 without their columns, which is enough to compile.
  const auto empty = []<class Table>(TableView<Table>& table, uint64_t rows) { table = TableView<Table>::check({}, rows); };
  Tpch tables;
  empty(tables.region, 5);
  empty(tables.nation, 25);
  empty(tables.supplier, 10'000);
  empty(tables.customer, 150'000);
  empty(tables.part, 200'000);
  empty(tables.partsupp, 800'000);
  empty(tables.orders, 1'500'000);
  empty(tables.lineitem, 6'001'215);
  Compiler compiler;
  int pipelines = 0;
  compiler.onCompile = [&](const char* table, const ir::Function& fn) {
    std::string text = fn.dump();
    for (size_t at = 0; (at = text.find('\n', at)) != text.npos && ++at < text.size();) text.insert(at, "// ");
    std::print("// {}, pipeline {} over {}, strategy {}\n// {}", query.name, ++pipelines, table, name(strategy), text);
    const auto code = compiler.lastCode();
    std::println("{}_{}:", table, pipelines);
    for (size_t i = 0; i < code.size(); ++i) {
      if (i && i == compiler.lastEntry()) std::println("{}_{}_entry:", table, pipelines);
      std::println(".long {:#010x}", code[i]);
    }
  };
  query.compile(compiler, tables, strategy, 0);
}

/// What happens only once in a process, in ns.
struct FirstTimes {
  uint64_t setup = 0, compile = 0, run = 0;
};

/// Makes the first compiler of this process, compiles the query with strategy C and runs it on one thread.
FirstTimes firstTimes(const Query& query, const Tpch& tables) {
  const uint64_t start = nowNs();
  Compiler compiler;
  const uint64_t made = nowNs();
  const auto compiled = query.compile(compiler, tables, Strategy::VectorFilter, 0);
  const uint64_t ready = nowNs();
  const Lines lines = compiled->run(WorkerPool::serial());
  const uint64_t end = nowNs();
  if (lines.empty() || lines[0] == "NULL") throw std::runtime_error("no row passed the filters, so this measures nothing");
  return {made - start, ready - made, end - ready};
}

/// The first times over a handful of rows. As every process has only one of each, scripts/bench_cold.py starts many.
void cold(const Query& query) {
  const TinyTpch tiny;
  const FirstTimes first = firstTimes(query, tiny.view());
  std::println("{} {} {}", first.setup, first.compile, first.run);
}

/// Compiles the query again and again and returns the times in ns.
std::vector<uint64_t> compileTimes(const Query& query, Compiler& compiler, const Tpch& tables, Strategy strategy, int repeats) {
  std::vector<uint64_t> times;
  for (int i = 0; i < repeats; ++i) {
    const uint64_t start = nowNs();
    const auto compiled = query.compile(compiler, tables, strategy, 0);
    times.push_back(nowNs() - start);
  }
  return times;
}

/// Makes a plan that is data again and again and returns the times in ns. They are part of those that compileTimes returns.
std::vector<uint64_t> planTimes(const Query& query, int repeats) {
  std::vector<uint64_t> times;
  for (int i = 0; i < repeats; ++i) {
    std::array<std::byte, 8192> buffer;
    const uint64_t start = nowNs();
    std::pmr::monotonic_buffer_resource memory(buffer.data(), buffer.size());
    plan::Plan plan(&memory);
    query.plan(plan, 0);
    times.push_back(nowNs() - start);
  }
  return times;
}

/// `loading` is how long it took to map the columns and to check their values.
void bench(const Query& query, const Tpch& tables, uint64_t loading, int repeats) {
  const FirstTimes first = firstTimes(query, tables); // before anything else warms up
  std::println("once per process (ms)\n  map and check the columns                  {:9.3f}\n  make the compiler                          {:9.3f}\n"
               "  first compilation, strategy C              {:9.3f}\n  first execution, strategy C, 1 worker      {:9.3f}",
               static_cast<double>(loading) / 1e6, static_cast<double>(first.setup) / 1e6, static_cast<double>(first.compile) / 1e6,
               static_cast<double>(first.run) / 1e6);

  Compiler compiler;
  std::println("\ncompile with a warm context, 10000 runs (us)   P50     P99   pipelines   bytes");
  if (query.plan) {
    auto times = planTimes(query, 10'000);
    std::println("  {:42} {:5.2f}   {:5.2f}", "of this, make the plan", percentile(times, .5) / 1e3, percentile(times, .99) / 1e3);
  }
  for (Strategy s : kStrategies) {
    auto times = compileTimes(query, compiler, tables, s, 10'000);
    size_t pipelines = 0, bytes = 0;
    compiler.onCompile = [&](const char*, const ir::Function& fn) { ++pipelines, bytes += compiler.lastCode().size_bytes() + fn.mapBytes().size(); };
    query.compile(compiler, tables, s, 0);
    compiler.onCompile = nullptr;
    std::println("  {:42} {:5.2f}   {:5.2f}   {:9}   {:5}", name(s), percentile(times, .5) / 1e3, percentile(times, .99) / 1e3, pipelines, bytes);
  }

  struct Variant {
    std::string name;
    unsigned workers;
    std::function<Lines()> run;
    std::vector<uint64_t> times = {};
  };
  std::vector<Variant> variants;
  for (const Baseline& b : query.baselines) variants.emplace_back(b.name, 1, [&] { return b.run(tables); });
  std::vector<std::unique_ptr<CompiledQuery>> compiled;
  for (Strategy s : kStrategies) compiled.push_back(query.compile(compiler, tables, s, 0));
  WorkerPool all;
  for (WorkerPool* pool : {&WorkerPool::serial(), &all})
    for (size_t i = 0; i < compiled.size(); ++i)
      variants.emplace_back(std::format("JIT {}", name(kStrategies[i])), pool->size(), [&, i, pool] { return compiled[i]->run(*pool); });
  const Lines expected = query.reference ? query.reference(tables, 0) : compiled[0]->run(WorkerPool::serial());
  const uint64_t rows = tables.lineitem.rows(); // most queries read it
  std::println("\nexecute, {} lineitems, {} runs (ms)   workers      min   median   ns/lineitem", rows, repeats);
  for (int i = 0; i < repeats; ++i) { // take turns, so that other load on the machine hits all of them
    for (Variant& v : variants) {
      const uint64_t start = nowNs();
      const Lines got = v.run();
      v.times.push_back(nowNs() - start);
      if (got != expected) throw std::runtime_error(std::format("{}: wrong result", v.name));
    }
  }
  for (Variant& v : variants) {
    const double median = percentile(v.times, .5), best = static_cast<double>(v.times.front());
    std::print("  {:36} {:9}  {:7.2f}  {:7.2f}", v.name, v.workers, best / 1e6, median / 1e6);
    if (rows) std::print("  {:7.2f}", best / static_cast<double>(rows));
    std::println("");
  }
  std::print("\nmost memory for tables and intermediate rows (MB)");
  for (WorkerPool* pool : {&WorkerPool::serial(), &all}) {
    memoryPeak(true);
    compiled.back()->run(*pool);
    std::print("  {} worker{}: {:.2f}", pool->size(), pool->size() == 1 ? "" : "s", static_cast<double>(memoryPeak()) / 1e6);
  }
  std::println("");
}

using StrategyTimes = std::array<double, kStrategies.size()>;

/// The median time of every strategy, in ms.
StrategyTimes medianTimes(std::span<const std::unique_ptr<CompiledQuery>> compiled, WorkerPool& pool, int repeats) {
  std::array<std::vector<uint64_t>, kStrategies.size()> times;
  const Lines expected = compiled[0]->run(pool);
  for (int i = 0; i < repeats; ++i) {
    for (size_t s = 0; s < compiled.size(); ++s) {
      const uint64_t start = nowNs();
      const Lines got = compiled[s]->run(pool);
      times[s].push_back(nowNs() - start);
      if (got != expected) throw std::runtime_error(std::format("strategy {}: wrong result", name(kStrategies[s])));
    }
  }
  StrategyTimes medians;
  std::ranges::transform(times, medians.begin(), [](auto& t) { return percentile(t, .5) / 1e6; });
  return medians;
}

/// Times every strategy with 1, 2, 4, ... workers, up to one per core, and prints the median in ms.
void scaling(const Query& query, const Tpch& tables, int repeats) {
  Compiler compiler;
  std::vector<std::unique_ptr<CompiledQuery>> compiled;
  for (Strategy s : kStrategies) compiled.push_back(query.compile(compiler, tables, s, 0));
  const unsigned cores = std::max(1u, std::thread::hardware_concurrency());
  std::println("median of {} runs (ms)\nworkers        A        B       B'        C", repeats);
  for (unsigned workers = 1;; workers = std::min(2 * workers, cores)) {
    WorkerPool pool(workers);
    std::print("{:7}", workers);
    for (double ms : medianTimes(compiled, pool, repeats)) std::print("  {:7.2f}", ms);
    std::println("");
    if (workers == cores) break;
  }
}

/// Times all queries with every strategy, with one worker and with one per core.
void benchAll(const std::filesystem::path& dir, int repeats) {
  TpchColumns columns;
  for (const Query& query : tpchQueries()) columns |= query.columns;
  const TpchFiles files(dir, columns);
  const Tpch tables = files.view();
  WorkerPool pool;
  std::println("       compile  execute, median of {} runs (ms)\n          (us)   with 1 worker                          with {} workers\n"
               "query        C        A        B       B'        C        A        B       B'        C", repeats, pool.size());
  for (const Query& query : tpchQueries()) {
    Compiler compiler;
    auto compiling = compileTimes(query, compiler, tables, Strategy::VectorFilter, 1000);
    std::print("{:5}  {:7.2f}", query.name, percentile(compiling, .5) / 1e3);
    std::vector<std::unique_ptr<CompiledQuery>> compiled;
    for (Strategy s : kStrategies) compiled.push_back(query.compile(compiler, tables, s, 0));
    for (WorkerPool* p : {&WorkerPool::serial(), &pool})
      for (double ms : medianTimes(compiled, *p, repeats)) std::print("  {:7.2f}", ms);
    std::println("");
  }
}

/// The date before which about `share` of the rows were shipped.
Date shipdateQuantile(const TableView<Lineitem>& table, double share) {
  std::vector<uint64_t> histogram(Lineitem::shipdate.max + 1u);
  const uint16_t* days = table.data(Lineitem::shipdate);
  for (uint64_t i = 0; i < table.rows(); ++i) ++histogram[days[i]];
  const auto target = static_cast<uint64_t>(share * static_cast<double>(table.rows()));
  uint64_t rows = 0, day = 0;
  while (day < histogram.size() && rows < target) rows += histogram[day++];
  return {day};
}

/// Times every strategy at rising selectivity and prints CSV with ns per row, best of `repeats`.
///   1 predicate:  only the date range restricts; the other two predicates always hold and fold away
///   3 predicates: each keeps about the cube root of the target, which is hardest to predict
void selectivity(const TableView<Lineitem>& table, int repeats) {
  Compiler compiler;
  std::println("predicates,selectivity,A,B,B',C");
  for (int predicates : {1, 3}) {
    for (double target : {.01, .02, .05, .1, .2, .3, .4, .5, .6, .7, .8, .9, .95, .98}) {
      Q6Params q{.from = {0}, .discountLo = {0}, .discountHi = {10}, .quantity = {51}};
      double date = target;
      if (predicates == 3) {
        if (target > .85) continue; // the discount alone removes one row in eleven
        const double each = std::cbrt(target);
        const auto discounts = static_cast<uint64_t>(std::clamp(std::lround(each * 11), 1l, 10l));
        const auto quantities = static_cast<uint64_t>(std::clamp(std::lround(each * 50), 1l, 49l));
        q.discountHi = {discounts - 1};
        q.quantity = {quantities + 1};
        date = std::min(.98, target / (static_cast<double>(discounts) / 11 * static_cast<double>(quantities) / 50));
      }
      q.to = shipdateQuantile(table, date);
      const Q6State want = q6Reference(table, q);
      std::vector<Pipeline<Lineitem, Q6State>> pipelines;
      for (Strategy s : kStrategies) pipelines.push_back(compiler.compile<Lineitem, Q6State>(table.rows(), s, [&](auto scan) { planQ6(scan, q); }));
      std::vector<uint64_t> best(pipelines.size(), ~0ull);
      for (int i = 0; i < repeats; ++i) {
        for (size_t s = 0; s < pipelines.size(); ++s) {
          const uint64_t start = nowNs();
          Q6State got;
          const Status status = pipelines[s].run(table, got);
          best[s] = std::min(best[s], nowNs() - start);
          if (status != Status::Ok || got != want) throw std::runtime_error(std::format("strategy {}: wrong result", name(kStrategies[s])));
        }
      }
      std::print("{},{:.4f}", predicates, static_cast<double>(want.rows.raw) / static_cast<double>(table.rows()));
      for (uint64_t ns : best) std::print(",{:.3f}", static_cast<double>(ns) / static_cast<double>(table.rows()));
      std::println("");
    }
  }
}

std::string readAll(std::istream& in) { return {std::istreambuf_iterator<char>(in), {}}; }

/// Calls f(statement) for each statement in the text, and prints what follows .print as the DuckDB shell does.
template <class F>
void forEachStatement(std::string_view text, F&& f) {
  constexpr std::string_view kPrint = ".print ";
  for (;;) {
    text.remove_prefix(std::min(text.find_first_not_of(" \n\r\t;"), text.size()));
    if (text.empty()) return;
    if (text.starts_with(kPrint)) {
      const size_t end = std::min(text.find('\n'), text.size());
      std::println("{}", text.substr(kPrint.size(), end - kPrint.size()));
      text.remove_prefix(end);
      continue;
    }
    f(sql::takeStatement(text));
  }
}

/// Runs queries and prints their results.
void runSql(const Catalog& catalog, std::string_view text, bool timed) {
  Compiler compiler;
  WorkerPool pool;
  forEachStatement(text, [&](std::string_view statement) {
    sql::Timings times;
    const sql::CompiledSql query(compiler, catalog, statement, {}, &times);
    const uint64_t start = nowNs();
    const Result result = query.run(pool);
    const uint64_t ran = nowNs() - start;
    for (const std::string& line : printResult(result, pool)) std::println("{}", line);
    const auto us = [](uint64_t ns) { return static_cast<double>(ns) / 1e3; };
    if (timed)
      std::println(stderr, "parse {:.1f}, bind {:.1f}, plan {:.1f}, compile {:.1f}, run {:.1f} us", us(times.parse), us(times.bind), us(times.plan), us(times.compile), us(ran));
  });
}

/// Compiles each query again and again, runs it some times, and prints a line with the times of each step.
void timeSql(const Catalog& catalog, std::string_view text, int repeats) {
  constexpr int kCompilations = 2'000;
  Compiler compiler;
  WorkerPool pool;
  std::println("median us: parse    bind    plan  compile    total      P99   median ms: 1 worker  {} workers   peak MB", pool.size());
  forEachStatement(text, [&](std::string_view statement) {
    std::array<std::vector<uint64_t>, 5> steps;
    for (int i = 0; i < kCompilations; ++i) {
      sql::Timings t;
      const sql::CompiledSql query(compiler, catalog, statement, {}, &t);
      const std::array all{t.parse, t.bind, t.plan, t.compile, t.total()};
      for (size_t k = 0; k < all.size(); ++k) steps[k].push_back(all[k]);
    }
    const sql::CompiledSql query(compiler, catalog, statement);
    std::array<std::vector<uint64_t>, 2> runs;
    for (int i = 0; i < repeats; ++i)
      for (const bool many : {false, true}) {
        const uint64_t start = nowNs();
        query.run(many ? pool : WorkerPool::serial());
        runs[many].push_back(nowNs() - start);
      }
    memoryPeak(true);
    query.run(pool);
    const double peak = static_cast<double>(memoryPeak()) / 1e6;
    std::print("          ");
    for (auto& s : steps) std::print(" {:7.1f}", percentile(s, .5) / 1e3);
    std::println("  {:7.1f}   {:18.2f}  {:9.2f}  {:8.2f}", percentile(steps.back(), .99) / 1e3, percentile(runs[0], .5) / 1e6, percentile(runs[1], .5) / 1e6, peak);
  });
}

/// Runs queries in all ways that there are, which have to agree, and prints their results once. Returns whether all could run.
bool checkSql(const Catalog& catalog, std::string_view text) {
  Compiler compiler;
  WorkerPool pool;
  bool ok = true;
  forEachStatement(text, [&](std::string_view statement) {
    try {
      for (const std::string& line : sql::runInAllWays(compiler, catalog, statement, pool)) std::println("{}", line);
    } catch (const std::exception& e) {
      std::println("error: {}", e.what());
      ok = false;
    }
  });
  return ok;
}

/// Makes a table from CSV.
void createTable(const std::filesystem::path& dir, std::string_view definition) {
  std::pmr::monotonic_buffer_resource arena;
  const sql::ast::CreateTable* table = sql::parseCreateTable(definition, &arena);
  const RawTable raw = sql::readCsv(*table, readAll(std::cin));
  writeTable(raw, dir);
  std::println("created {} with {} rows", raw.name, raw.rows);
}

void explainSql(const Catalog& catalog, std::string_view text) {
  Compiler compiler;
  forEachStatement(text, [&](std::string_view statement) {
    std::string plan;
    std::vector<std::string> notes;
    const sql::CompiledSql query(compiler, catalog, statement, {.planner = {.notes = &notes}, .explanation = &plan});
    for (const std::string& n : notes) std::println("{}", n);
    std::println("{}", plan);
  });
}

/// Times what the planner has chosen and all that it has not, as long as that is another plan.
void timeChoices(const Catalog& catalog, std::string_view text, int repeats) {
  Compiler compiler;
  WorkerPool pool;
  forEachStatement(text, [&](std::string_view statement) {
    struct Candidate {
      const char* name;
      std::unique_ptr<sql::CompiledSql> query;
      std::array<std::vector<uint64_t>, 2> runs = {};
      double peak = 0;
    };
    std::vector<Candidate> all;
    std::vector<std::string> plans;
    const auto add = [&](const char* name, sql::Options options) {
      std::string plan;
      options.explanation = &plan;
      auto query = std::make_unique<sql::CompiledSql>(compiler, catalog, statement, options);
      plan += umb::name(query->strategy());
      if (std::ranges::contains(plans, plan)) return;
      plans.push_back(std::move(plan));
      all.push_back({name, std::move(query)});
    };
    add("as planned", {});
    for (const sql::Way& way : sql::allWays()) add(way.name, way.options);
    for (int i = 0; i < repeats; ++i) // in turns, so that all see the same noise
      for (Candidate& c : all)
        for (const bool many : {false, true}) {
          if (many) memoryPeak(true);
          const uint64_t start = nowNs();
          c.query->run(many ? pool : WorkerPool::serial());
          c.runs[many].push_back(nowNs() - start);
          if (many) c.peak = static_cast<double>(memoryPeak()) / 1e6;
        }
    std::println("{:<36} {:>9} {:>9} {:>9}", "median ms", "1 worker", std::format("{} workers", pool.size()), "peak MB");
    for (Candidate& c : all) std::println("{:<36} {:9.2f} {:9.2f} {:9.1f}", c.name, percentile(c.runs[0], .5) / 1e6, percentile(c.runs[1], .5) / 1e6, c.peak);
  });
}

/// The same queries with the literals in comparisons as parameters: how long the cache takes if it has the code, if only the
/// tables are others, and if it has to make the code; and how fast that code is next to the one that knows the literals.
void timePrepared(const std::filesystem::path& dir, std::string_view text, int repeats) {
  constexpr int kLookups = 2'000;
  Catalog catalog(dir);
  const Catalog twin(dir); // other tables with the same rows
  const std::array versions{catalog.tables(), twin.tables()};
  Compiler compiler;
  WorkerPool pool;
  std::println("us, P50 / P99:          hit        rebound           miss   code bytes   median ms, {0} worker and {1}: literals  parameters  parameters that were expected\n* made again for other tables", 1, pool.size());
  forEachStatement(text, [&](std::string_view statement) {
    const sql::Options options{.hideLiterals = true};
    sql::QueryCache cache(catalog);
    std::array<std::vector<uint64_t>, 3> times; // as in the heading
    bool again = false; // for other tables, too
    const auto get = [&](size_t to, sql::QueryCache::Outcome want) {
      using enum sql::QueryCache::Outcome;
      sql::QueryCache::Outcome outcome;
      const uint64_t start = nowNs();
      const auto query = cache.get(compiler, statement, options, &outcome);
      times[to].push_back(nowNs() - start);
      if (outcome == Stale && want == Rebound) again = true; // so many strings that they are not compared
      else if (outcome != want) throw std::runtime_error("the cache does something else than it should");
      return query->plan().codeBytes();
    };
    size_t bytes = 0;
    for (int i = 0; i < kLookups; ++i) {
      cache.clear();
      bytes = get(2, sql::QueryCache::Outcome::Miss);
      get(0, sql::QueryCache::Outcome::Hit);
      for (const auto& table : versions[static_cast<size_t>(i + 1) % 2]) catalog.add(table);
      get(1, sql::QueryCache::Outcome::Rebound);
    }

    const std::vector<sql::Argument> none;
    const std::array<sql::CompiledSql, 3> queries{{{compiler, catalog, statement}, {compiler, catalog, statement, options}, {compiler, catalog, statement, {.expected = &none, .hideLiterals = true}}}};
    std::array<std::array<std::vector<uint64_t>, 2>, 3> runs;
    for (int i = 0; i < repeats; ++i)
      for (size_t q = 0; q < queries.size(); ++q)
        for (const bool many : {false, true}) {
          const uint64_t start = nowNs();
          queries[q].run(many ? pool : WorkerPool::serial());
          runs[q][many].push_back(nowNs() - start);
        }
    std::print("            ");
    for (auto& t : times) std::print(" {:6.2f} /{:6.2f}", percentile(t, .5) / 1e3, percentile(t, .99) / 1e3);
    std::print(" {:12}{} ", bytes, again ? '*' : ' ');
    for (auto& r : runs) std::print("  {:8.2f} {:6.2f}", percentile(r[0], .5) / 1e6, percentile(r[1], .5) / 1e6);
    std::println("");
  });
}

/// A number, or else a string.
sql::Argument argumentOf(std::string_view text) {
  int64_t digits = 0;
  const size_t point = text.find('.');
  std::string plain(text);
  if (point != std::string_view::npos) plain.erase(point, 1);
  const auto [end, error] = std::from_chars(plain.data(), plain.data() + plain.size(), digits);
  if (error != std::errc() || end != plain.data() + plain.size()) return std::string(text);
  return sql::Argument::decimal(digits, point == std::string_view::npos ? 0 : static_cast<unsigned>(text.size() - point - 1));
}

using ValueSets = std::vector<std::pair<std::string, std::vector<sql::Argument>>>;
/// Queries with parameters, each in one line and followed by lines with values.
std::vector<std::pair<std::string, ValueSets>> queriesWithValues(std::string_view text) {
  const auto trimmed = [](std::string_view s) {
    s.remove_prefix(std::min(s.find_first_not_of(' '), s.size()));
    return s.substr(0, s.find_last_not_of(' ') + 1);
  };
  std::vector<std::pair<std::string, ValueSets>> all;
  for (const auto part : std::views::split(text, '\n')) {
    const std::string_view line(part.begin(), part.end());
    if (line.empty() || line.starts_with('#')) continue;
    if (!line.starts_with(' ')) {
      all.emplace_back(line, ValueSets());
      continue;
    }
    if (all.empty()) throw std::runtime_error("there are values without a query");
    auto& [name, values] = all.back().second.emplace_back(trimmed(line), std::vector<sql::Argument>());
    for (const auto value : std::views::split(line, '|')) values.push_back(argumentOf(trimmed(std::string_view(value.begin(), value.end()))));
  }
  return all;
}

/// Compares the plan that is made for these
/// values with the one that is made for others, with the one that is made for any, and with what a cache gives for them.
void timeValues(const Catalog& catalog, std::string_view text, int repeats) {
  Compiler compiler;
  WorkerPool pool;
  size_t runs = 0, slower = 0, slowerAny = 0, slowerCached = 0;
  std::vector<uint64_t> hits, others; // ns
  const auto measure = [&](const std::string& query, const ValueSets& sets) {
    std::println("{}", query);
    std::vector<std::shared_ptr<const sql::CompiledSql>> plans; // for each set, then one for any, and those that the cache gives for each set
    std::vector<std::string> texts(sets.size() + 1);
    for (size_t i = 0; i <= sets.size(); ++i) plans.push_back(std::make_shared<sql::CompiledSql>(compiler, catalog, query, sql::Options{.explanation = &texts[i], .expected = i < sets.size() ? &sets[i].second : nullptr}));
    sql::QueryCache cache(catalog);
    for (int i = 0; i < 1000; ++i)
      for (const auto& set : sets) {
        sql::QueryCache::Outcome outcome;
        const uint64_t start = nowNs();
        const auto got = cache.get(compiler, query, {.expected = &set.second}, &outcome);
        (outcome == sql::QueryCache::Outcome::Hit ? hits : others).push_back(nowNs() - start);
        if (i == 999) plans.push_back(got);
      }
    for (size_t mine = 0; mine < sets.size(); ++mine) {
      std::vector<std::array<std::vector<uint64_t>, 2>> times(plans.size());
      for (int i = 0; i < repeats; ++i)
        for (size_t p = 0; p < plans.size(); ++p)
          for (const bool many : {false, true}) {
            if (p > sets.size() && p != sets.size() + 1 + mine) continue;
            const uint64_t start = nowNs();
            plans[p]->run(sets[mine].second, many ? pool : WorkerPool::serial());
            times[p][many].push_back(nowNs() - start);
          }
      const auto of = [&](size_t p, bool many) { return percentile(times[p][many], .5) / 1e6; };
      const auto worst = [&](bool many) {
        size_t w = mine;
        for (size_t p = 0; p < sets.size(); ++p)
          if ((texts[p] != texts[mine] || plans[p]->strategy() != plans[mine]->strategy()) && of(p, many) > of(w, many)) w = p;
        return w;
      };
      std::print("  {:32}", sets[mine].first);
      for (const bool many : {false, true}) {
        const size_t w = worst(many);
        const double own = of(mine, many), other = of(w, many), any = of(sets.size(), many), cached = of(sets.size() + 1 + mine, many);
        const auto isSlower = [&](double t) { return t > own * 1.25 && t - own > .05; };
        std::print("  {:8.3f} {:8.3f} {:8.3f} {:8.3f}", own, cached, any, other);
        ++runs, slower += isSlower(other), slowerAny += isSlower(any), slowerCached += isSlower(cached);
      }
      std::println("");
    }
  };
  std::println("median ms for 1 and {} workers, with the plan for these values, from a cache, for any values and for the worst other ones", pool.size());
  for (const auto& [query, sets] : queriesWithValues(text)) measure(query, sets);
  std::println("of {} times, those that are more than a quarter longer than with the plan for the same values: {} with one from a cache, {} with the one for any, {} with one for others", runs, slowerCached, slowerAny, slower);
  std::println("a hit takes {:.2f} us (P99 {:.2f}), another plan {:.1f} us (P99 {:.1f}); {} plans", percentile(hits, .5) / 1e3, percentile(hits, .99) / 1e3, percentile(others, .5) / 1e3, percentile(others, .99) / 1e3, others.size());
}

/// Some threads run queries with a cache while another one puts the tables of two directories in place of each other. Each
/// result has to be that of one of both for each table. Returns whether all are.
bool replaceTables(const std::filesystem::path& first, const std::filesystem::path& second, std::string_view text, int seconds) {
  constexpr int kThreads = 6;
  const auto queries = queriesWithValues(text);
  const Catalog one(first), other(second);
  const auto sorted = [](Lines lines) {
    std::ranges::sort(lines);
    return lines;
  };
  Compiler compiler;
  std::vector<std::vector<std::vector<Lines>>> right(queries.size()); // for each query and its values, all that can come out
  for (size_t q = 0; q < queries.size(); ++q) {
    const auto& [query, sets] = queries[q];
    right[q].resize(sets.size());
    Catalog mixed;
    std::vector<std::string> used;
    for (const auto& table : one.tables()) {
      mixed.add(table);
      if (query.contains(" " + table->name() + " ")) used.push_back(table->name());
    }
    for (uint32_t mix = 0; mix < uint32_t{1} << used.size(); ++mix) {
      for (size_t t = 0; t < used.size(); ++t) mixed.add((mix >> t & 1 ? other : one).find(used[t]));
      const sql::CompiledSql code(compiler, mixed, query);
      for (size_t i = 0; i < sets.size(); ++i) right[q][i].push_back(sorted(printResult(code.run(sets[i].second))));
    }
  }

  Catalog catalog;
  for (const auto& table : one.tables()) catalog.add(table);
  sql::QueryCache cache(catalog);
  std::atomic<bool> done = false;
  std::atomic<uint64_t> wrong = 0, failed = 0, swaps = 0;
  std::array<std::array<std::vector<uint64_t>, 5>, kThreads> times; // ns, for each outcome
  std::vector<std::thread> threads;
  for (size_t t = 0; t < kThreads; ++t)
    threads.emplace_back([&, t] {
      Compiler mine;
      for (uint64_t i = t * 7919; !done; i += 7919) {
        const size_t q = i % queries.size(), v = i / queries.size() % queries[q].second.size();
        const auto& arguments = queries[q].second[v].second;
        try {
          sql::QueryCache::Outcome outcome;
          const uint64_t start = nowNs();
          const auto code = cache.get(mine, queries[q].first, {.expected = &arguments}, &outcome);
          times[t][static_cast<size_t>(outcome)].push_back(nowNs() - start);
          wrong += !std::ranges::contains(right[q][v], sorted(printResult(code->run(arguments))));
        } catch (const std::exception& e) {
          if (!failed++) std::println(stderr, "{} for {}: {}", queries[q].first, queries[q].second[v].first, e.what());
        }
      }
    });
  const auto tables = one.tables();
  const uint64_t end = nowNs() + static_cast<uint64_t>(seconds) * 1'000'000'000;
  for (uint64_t i = 1; nowNs() < end; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    const auto& table = tables[i * 5 % tables.size()];
    catalog.add((i / tables.size() % 2 ? one : other).find(table->name()));
    ++swaps;
  }
  done = true;
  for (std::thread& t : threads) t.join();
  uint64_t runs = 0;
  for (size_t outcome = 0; outcome < 5; ++outcome) {
    std::vector<uint64_t> all;
    for (const auto& t : times) all.insert(all.end(), t[outcome].begin(), t[outcome].end());
    runs += all.size();
    if (!all.empty()) std::println("{:8} {:13} {:7.2f} us (P99 {:.2f})", all.size(), std::array{"hits", "rebound", "misses", "stale", "other plans"}[outcome], percentile(all, .5) / 1e3, percentile(all, .99) / 1e3);
  }
  std::println("{} queries while tables were replaced {} times: {} wrong results, {} errors", runs, swaps.load(), wrong.load(), failed.load());
  return !wrong && !failed;
}

int usage() {
  std::println(stderr, "usage: umbrette import <table> <dir>          read its rows from stdin (see scripts/gen_tpch.sh)\n"
                       "       umbrette run <query> <dir>             run a query such as q6 with generated code\n"
                       "       umbrette sweep <query> <dir>           run it with every parameter set\n"
                       "       umbrette sql <query>                   print the same in SQL (see scripts/check.sh)\n"
                       "       umbrette create <dir> <sql>            make a table from a CREATE TABLE and CSV from stdin\n"
                       "       umbrette query <dir> [sql]             run queries in SQL, from here or from stdin\n"
                       "       umbrette check <dir> [sql]             run them in all ways, which have to agree\n"
                       "       umbrette explain <dir> [sql]           print the plans\n"
                       "       umbrette times <dir> [runs]            time each step of the queries from stdin\n"
                       "       umbrette choices <dir> [runs]          time them with each choice of the planner, and without it\n"
                       "       umbrette prepared <dir> [runs]         time them with parameters and a cache for the code\n"
                       "       umbrette values <dir> [runs]           time plans for some values of parameters with others\n"
                       "       umbrette replace <dir> <dir> [seconds] run them while the tables of both take the place of each other\n"
                       "       umbrette bench <query> <dir> [runs]    measure compilation and execution\n"
                       "       umbrette scaling <query> <dir> [runs]  time it with more and more workers\n"
                       "       umbrette cold <query>                  time what happens once per process, in ns: make\n"
                       "                                              the compiler, compile, execute (see scripts/bench_cold.py)\n"
                       "       umbrette dump <query> [strategy 0-3]   print IR and machine code as assembler input\n"
                       "       umbrette tpch <dir> [runs]             measure all queries\n"
                       "       umbrette selectivity <dir> [runs]      time Q6 from 1% to 98% matching rows\n"
                       "q1-layout, q3-layout and q6-layout are the same plans with layouts that are computed instead of C++ structs,\n"
                       "q1-plan, q3-plan, q6-plan, q8-plan, q13-plan, q16-plan and q21-plan the same as data");
  return 2;
}

int command(std::string_view verb, const Query& query, const std::vector<std::string>& args) {
  const auto number = [&](size_t i, int otherwise) { return args.size() > i ? std::stoi(args[i]) : otherwise; };
  if (verb == "sql") return printSql(query), 0;
  if (verb == "cold") return cold(query), 0;
  if (verb == "dump") return dump(query, kStrategies.at(static_cast<size_t>(number(2, 0)))), 0;
  if (args.size() < 3) return usage();
  const uint64_t start = nowNs();
  const TpchFiles files(args[2], query.columns);
  const uint64_t loading = nowNs() - start;
  const Tpch tables = files.view();
  if (verb == "sweep") return sweep(query, tables), 0;
  if (verb == "scaling") return scaling(query, tables, std::max(1, number(3, 31))), 0;
  if (verb == "bench") return bench(query, tables, loading, std::max(1, number(3, 31))), 0;
  if (verb != "run") return usage();
  Compiler compiler;
  WorkerPool pool;
  for (const std::string& line : query.compile(compiler, tables, Strategy::VectorFilter, 0)->run(pool)) std::println("{}", line);
  return 0;
}

} // namespace

int main(int argc, char** argv) try {
  const std::vector<std::string> args(argv + 1, argv + argc);
  if (args.size() < 2) return usage();
  preferPerformanceCores();
  const int repeats = args.size() > 2 && (args[0] == "tpch" || args[0] == "selectivity" || args[0] == "times" || args[0] == "choices" || args[0] == "prepared" || args[0] == "values") ? std::max(1, std::stoi(args[2])) : 31;
  if (args[0] == "import" && args.size() == 3)
    return importAnyOf<Region, Nation, Supplier, Customer, Part, Partsupp, Orders, Lineitem>(args[1], args[2]) ? 0 : usage();
  if (args[0] == "create" && args.size() == 3) return createTable(args[1], args[2]), 0;
  if (args[0] == "query" || args[0] == "check" || args[0] == "explain") {
    const Catalog catalog(args[1]);
    const std::string text = args.size() > 2 ? args[2] : readAll(std::cin);
    if (args[0] == "query") runSql(catalog, text, args.size() > 2);
    if (args[0] == "check") return checkSql(catalog, text) ? 0 : 1;
    if (args[0] == "explain") explainSql(catalog, text);
    return 0;
  }
  if (args[0] == "times") return timeSql(Catalog(args[1]), readAll(std::cin), repeats), 0;
  if (args[0] == "choices") return timeChoices(Catalog(args[1]), readAll(std::cin), repeats), 0;
  if (args[0] == "values") return timeValues(Catalog(args[1]), readAll(std::cin), repeats), 0;
  if (args[0] == "replace" && args.size() > 2) return replaceTables(args[1], args[2], readAll(std::cin), args.size() > 3 ? std::stoi(args[3]) : 5) ? 0 : 1;
  if (args[0] == "prepared") return timePrepared(args[1], readAll(std::cin), repeats), 0;
  if (args[0] == "tpch") return benchAll(args[1], repeats), 0;
  if (args[0] == "selectivity") return selectivity(TpchFiles(args[1], q6().columns).view().lineitem, repeats), 0;
  for (const auto queries : {tpchQueries(), layoutQueries(), planQueries()})
    for (const Query& query : queries)
      if (query.name == args[1]) return command(args[0], query, args);
  return usage();
} catch (const std::exception& e) {
  std::println(stderr, "umbrette: {}", e.what());
  return 1;
}

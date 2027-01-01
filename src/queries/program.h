#pragma once
// A query as a sequence of pipelines over the TPC-H tables, and what the command line needs to know about it.
#include <filesystem>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "umb/codegen.h"
#include "umb/compiled_plan.h"
#include "umb/layout_scan.h"

namespace umb {

/// The columns of all tables that a query reads.
struct TpchColumns {
  ColumnSet<Region> region;
  ColumnSet<Nation> nation;
  ColumnSet<Supplier> supplier;
  ColumnSet<Customer> customer;
  ColumnSet<Part> part;
  ColumnSet<Partsupp> partsupp;
  ColumnSet<Orders> orders;
  ColumnSet<Lineitem> lineitem;

  template <class... C>
  explicit TpchColumns(const C&... columns) { (add(columns), ...); }
  TpchColumns& operator|=(const TpchColumns& o);

private:
  template <class L, class T> void add(const Column<Region, L, T>& c) { region.set(c.index); }
  template <class L, class T> void add(const Column<Nation, L, T>& c) { nation.set(c.index); }
  template <class L, class T> void add(const Column<Supplier, L, T>& c) { supplier.set(c.index); }
  template <class L, class T> void add(const Column<Customer, L, T>& c) { customer.set(c.index); }
  template <class L, class T> void add(const Column<Part, L, T>& c) { part.set(c.index); }
  template <class L, class T> void add(const Column<Partsupp, L, T>& c) { partsupp.set(c.index); }
  template <class L, class T> void add(const Column<Orders, L, T>& c) { orders.set(c.index); }
  template <class L, class T> void add(const Column<Lineitem, L, T>& c) { lineitem.set(c.index); }
};

struct Tpch {
  TableView<Region> region;
  TableView<Nation> nation;
  TableView<Supplier> supplier;
  TableView<Customer> customer;
  TableView<Part> part;
  TableView<Partsupp> partsupp;
  TableView<Orders> orders;
  TableView<Lineitem> lineitem;
};
/// The same for plans that are data. Refers to `tables`.
std::array<TableData, kTables.size()> tableData(const Tpch& tables);

/// The tables in `<dir>`. Those without a requested column stay empty.
class TpchFiles {
public:
  TpchFiles(const std::filesystem::path& dir, const TpchColumns& columns);
  Tpch view() const;

private:
  MappedTable<Region> region_;
  MappedTable<Nation> nation_;
  MappedTable<Supplier> supplier_;
  MappedTable<Customer> customer_;
  MappedTable<Part> part_;
  MappedTable<Partsupp> partsupp_;
  MappedTable<Orders> orders_;
  MappedTable<Lineitem> lineitem_;
};

using Lines = std::vector<std::string>; // rows of a result, their columns separated by '|'
/// Averages have six digits behind the point.
Lines printResult(const Result& result, WorkerPool& pool);

/// The steps of a query. They are compiled when they are added and run in the same order.
template <class State>
class Steps {
public:
  Steps(Compiler& compiler, Strategy strategy) : compiler_(compiler), strategy_(strategy) {}

  /// f(State&, WorkerPool&), in C++.
  template <class F>
  void then(F&& f) {
    struct Own final : Step {
      explicit Own(F&& f) : f(std::forward<F>(f)) {}
      void run(State& state, WorkerPool& pool) const override { f(state, pool); }
      std::remove_cvref_t<F> f;
    };
    steps_.push_back(std::make_unique<Own>(std::forward<F>(f)));
  }

protected:
  template <class Table, class Plan, class... Args>
  void addScan(const TableView<Table>& table, Plan&& plan, const Args&... args) {
    then([table, pipeline = compiler_.compile<Table, State>(table.rows(), strategy_, plan, &bounds_, args...)](State& state, WorkerPool& pool) {
      if (pipeline.run(table, state, pool) != Status::Ok) throw std::overflow_error("a sum exceeds 64 bits");
    });
  }
  void runOn(State& state, WorkerPool& pool) const {
    for (const auto& step : steps_) step->run(state, pool);
  }

private:
  struct Step {
    virtual ~Step() = default;
    virtual void run(State& state, WorkerPool& pool) const = 0;
  };
  Compiler& compiler_;
  Strategy strategy_;
  ir::SumBounds bounds_; // after all steps so far
  std::vector<std::unique_ptr<Step>> steps_;
};

/// A plan whose State is a struct.
template <class State>
class Program : public Steps<State> {
public:
  using Steps<State>::Steps;

  /// Makes entries for all keys that occur in the column. Has to come before the pipelines that use them.
  template <class Entry, class Table, class T>
  void reserve(DenseTable<Entry> State::*to, const TableView<Table>& table, const Column<Table, typename Entry::Key, T>& key) {
    this->then([to, table, key](State& state, WorkerPool& pool) { (state.*to).reserve(table.largest(key), pool); });
  }
  template <class Table, class Plan>
  void scan(const TableView<Table>& table, Plan&& plan) { this->addScan(table, plan); }

  std::unique_ptr<State> run(WorkerPool& pool) const {
    auto state = std::make_unique<State>();
    this->runOn(*state, pool);
    return state;
  }
};

/// A plan that computes its layouts. All slots have to be there before the first scan, which freezes them. The
/// states that `run` makes may not outlive the program.
template <>
class Program<QueryState> : public Steps<QueryState> {
public:
  using Steps::Steps;

  StateLayout& slots() { return layout_; }
  template <class Table, class Plan>
  void scan(const TableView<Table>& table, Plan&& plan) {
    if (!std::exchange(frozen_, true)) layout_.freeze();
    addScan(table, plan, layout_);
  }
  /// How to make the result: f(const QueryState&, WorkerPool&).
  template <class F>
  void output(F&& f) { output_ = std::forward<F>(f); }

  std::unique_ptr<QueryState> run(WorkerPool& pool) const {
    auto state = std::make_unique<QueryState>(layout_);
    runOn(*state, pool);
    return state;
  }
  Lines result(const QueryState& state, WorkerPool& pool) const { return output_(state, pool); }

private:
  StateLayout layout_;
  bool frozen_ = false;
  std::function<Lines(const QueryState&, WorkerPool&)> output_;
};

class CompiledQuery {
public:
  virtual ~CompiledQuery() = default;
  virtual Lines run(WorkerPool& pool) const = 0;
};

/// The query written in C++, to compare with.
struct Baseline {
  const char* name;
  Lines (*run)(const Tpch&); // with the first parameter set
};

/// A query with its parameter sets, of which the first holds the validation values of the specification.
struct Query {
  std::string_view name;
  TpchColumns columns;
  size_t parameterSets;
  /// The tables have to outlive the result.
  std::unique_ptr<CompiledQuery> (*compile)(Compiler&, const Tpch&, Strategy, size_t parameterSet);
  /// The same in SQL, with the columns formatted like ours and, if the original order is ambiguous, more of them in ORDER BY.
  std::string (*sql)(size_t parameterSet);
  /// An independent C++ version, or null.
  Lines (*reference)(const Tpch&, size_t parameterSet) = nullptr;
  std::span<const Baseline> baselines = {};
  /// Makes the plan, if it is data. `compile` begins with that.
  void (*plan)(plan::Plan& plan, size_t parameterSet) = nullptr;
};

/// Q has kName, kColumns, Params, State, parameterSets(), plan(program, tables, params),
/// result(state, tables, params) and sql(params). The result can also ask for the workers. If the State is a
/// QueryState, the plan says how to make the result. Optional are reference(tables, params) and kBaselines.
template <class Q>
Query makeQuery() {
  static const std::vector<typename Q::Params> kSets = Q::parameterSets();
  class Compiled final : public CompiledQuery {
  public:
    Compiled(Compiler& compiler, const Tpch& tables, Strategy strategy, const typename Q::Params& params)
        : program_(compiler, strategy), tables_(tables), params_(params) {
      Q::plan(program_, tables, params);
    }
    Lines run(WorkerPool& pool) const override {
      const auto state = program_.run(pool);
      if constexpr (std::same_as<typename Q::State, QueryState>) return program_.result(*state, pool);
      else if constexpr (requires { Q::result(*state, tables_, params_, pool); }) return Q::result(*state, tables_, params_, pool);
      else return Q::result(*state, tables_, params_);
    }

  private:
    Program<typename Q::State> program_;
    const Tpch& tables_;
    const typename Q::Params& params_;
  };
  Query query{Q::kName, Q::kColumns, kSets.size(),
              [](Compiler& compiler, const Tpch& tables, Strategy strategy, size_t set) -> std::unique_ptr<CompiledQuery> {
                return std::make_unique<Compiled>(compiler, tables, strategy, kSets.at(set));
              },
              [](size_t set) { return Q::sql(kSets.at(set)); }};
  if constexpr (requires { &Q::reference; }) query.reference = [](const Tpch& t, size_t set) { return Q::reference(t, kSets.at(set)); };
  if constexpr (requires { Q::kBaselines; }) query.baselines = Q::kBaselines;
  return query;
}

/// The same for a plan that is data: Q has plan(builder, params) in place of State, plan and result.
template <class Q>
Query makePlanQuery() {
  static const std::vector<typename Q::Params> kSets = Q::parameterSets();
  class Compiled final : public CompiledQuery {
  public:
    Compiled(Compiler& compiler, const plan::Plan& plan, const Tpch& tables, Strategy strategy)
        : tables_(tableData(tables)), plan_(compiler, plan, tables_, strategy) {}
    Lines run(WorkerPool& pool) const override { return printResult(plan_.run(tables_, pool), pool); }

  private:
    const std::array<TableData, kTables.size()> tables_;
    plan::CompiledPlan plan_;
  };
  Query query{Q::kName, Q::kColumns, kSets.size(),
              [](Compiler& compiler, const Tpch& tables, Strategy strategy, size_t set) -> std::unique_ptr<CompiledQuery> {
                std::array<std::byte, 8192> buffer;
                std::pmr::monotonic_buffer_resource memory(buffer.data(), buffer.size());
                plan::Plan plan(&memory);
                Q::plan(plan::Builder(plan), kSets.at(set));
                return std::make_unique<Compiled>(compiler, plan, tables, strategy);
              },
              [](size_t set) { return Q::sql(kSets.at(set)); }};
  query.plan = [](plan::Plan& plan, size_t set) { Q::plan(plan::Builder(plan), kSets.at(set)); };
  query.reference = [](const Tpch& t, size_t set) { return Q::reference(t, kSets.at(set)); };
  query.baselines = Q::kBaselines;
  return query;
}

/// All 22, in their order.
std::span<const Query> tpchQueries();
/// Plans that compute their layouts, for queries that are also among the 22.
std::span<const Query> layoutQueries();
/// Plans that are data, for the same queries.
std::span<const Query> planQueries();

// Defined next to each query.
Query q1(), q2(), q3(), q4(), q5(), q6(), q7(), q8(), q9(), q10(), q11(), q12(), q13(), q14(), q15(), q16(), q17(), q18(), q19(),
    q20(), q21(), q22();
Query q1Layout(), q3Layout(), q6Layout();
Query q1Plan(), q3Plan(), q6Plan();

} // namespace umb

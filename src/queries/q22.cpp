// TPC-H Q22: customers with a good balance and no orders, by country code of their phone number.
#include "queries/common.h"

namespace umb {

namespace {
struct Q22 {
  static constexpr std::string_view kName = "q22";
  inline static const TpchColumns kColumns{Customer::custkey, Customer::phone, Customer::acctbal, Orders::custkey};
  struct Params {
    std::array<uint64_t, 7> codes{13, 31, 23, 29, 30, 18, 17};
  };

  struct Digit {
    static constexpr uint64_t kMax = 10; // stands for anything that is not a digit
    uint64_t raw = 0;
  };
  using Code = Combined<Digit, Digit>;

  /// The result of the scalar subquery: a table with one row.
  struct Average {
    using Key = Count;
    Stored<Balance, uint32_t> balance; // rounded down
  };
  struct Group {
    Count customers;
    Balance balance; // each customer adds Balance::kZero more
  };
  struct State {
    DenseTable<Member<Customer>> ordered;
    DenseTable<Average> average;
    Balance sum;
    Count rows;
    std::array<Group, Code::kMax + 1> groups;
  };

  template <class S>
  static auto countryCode(const S& s) {
    const auto digit = [&](uint32_t position) {
      return map<Digit>(s.character(Customer::phone, position), [](Char c) { return Digit{c.raw >= '0' && c.raw <= '9' ? c.raw - '0' : 10}; });
    };
    return combined(digit(0), digit(1));
  }
  static auto isWanted(const Params& q) {
    return [&q](Code c) {
      const uint64_t tens = c.get<0>().raw, ones = c.get<1>().raw;
      return tens < 10 && ones < 10 && std::ranges::contains(q.codes, tens * 10 + ones);
    };
  }

  static void plan(Program<State>& p, const Tpch& t, const Params& q) {
    p.scan(t.customer, [&](auto s) {
      s.filter(s[Customer::acctbal] > Balance{Balance::kZero}, where(countryCode(s), isWanted(q)));
      s.state(&State::sum) += s[Customer::acctbal];
      ++s.state(&State::rows);
    });
    p.then([](State& state, WorkerPool&) {
      state.average.reserve(0);
      state.average[0].balance.raw = state.rows.raw ? static_cast<uint32_t>(state.sum.raw / state.rows.raw) : UINT32_MAX;
    });
    p.reserve(&State::ordered, t.customer, Customer::custkey);
    p.scan(t.orders, [](auto s) {
      const auto customer = s.at(&State::ordered, s[Orders::custkey]);
      s.filter(customer.unmarked(&Member<Customer>::yes)); // most are: then the workers need not fight for the cache line
      customer.mark(&Member<Customer>::yes);
    });
    p.scan(t.customer, [&](auto s) {
      const auto code = countryCode(s);
      s.filter(s[Customer::acctbal] > Balance{Balance::kZero}, where(code, isWanted(q)));
      s.filter(s.at(&State::average, Count{0}).get(&Average::balance) < s[Customer::acctbal]);
      s.filter(s.at(&State::ordered, s[Customer::custkey]).unmarked(&Member<Customer>::yes));
      const auto group = s.groupBy(&State::groups, code);
      group[&Group::balance] += s[Customer::acctbal];
      ++group[&Group::customers];
    });
  }

  static Lines result(const State& state, const Tpch&, const Params&) {
    Lines lines;
    for (size_t i = 0; i < state.groups.size(); ++i) {
      const Group& g = state.groups[i];
      if (!g.customers.raw) continue;
      const auto cents = static_cast<int64_t>(g.balance.raw) - static_cast<int64_t>(g.customers.raw) * Balance::kZero;
      lines.push_back(std::format("{}{}|{}|{}", Code{i}.get<0>().raw, Code{i}.get<1>().raw, g.customers.raw, signedDecimal<2>(cents)));
    }
    return lines;
  }

  static std::vector<Params> parameterSets() {
    std::vector<Params> all{{}};
    for (uint64_t i = 0; i < 25; ++i) {
      Params q;
      for (uint64_t k = 0; k < 7; ++k) q.codes[k] = 10 + (i + k * 4) % 25;
      all.push_back(q);
    }
    return all;
  }
  static std::string sql(const Params& q) {
    std::string codes;
    for (uint64_t code : q.codes) codes += std::format("{}'{}'", codes.empty() ? "" : ", ", code);
    return std::format(R"(
SELECT cntrycode, count(*), sum(c_acctbal) FROM (
  SELECT substring(c_phone FROM 1 FOR 2) AS cntrycode, c_acctbal FROM customer
  WHERE substring(c_phone FROM 1 FOR 2) IN ({0})
    AND c_acctbal > (SELECT avg(c_acctbal) FROM customer WHERE c_acctbal > 0.00 AND substring(c_phone FROM 1 FOR 2) IN ({0}))
    AND NOT EXISTS (SELECT * FROM orders WHERE o_custkey = c_custkey))
GROUP BY cntrycode ORDER BY cntrycode)", codes);
  }
};
} // namespace

Query q22() { return makeQuery<Q22>(); }

} // namespace umb

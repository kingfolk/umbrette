#include "queries/tiny.h"

#include <cstring>
#include <initializer_list>

namespace umb {

namespace {
/// The rows of a table, built up one by one.
template <class Table>
class Rows {
  template <class C>
  struct Values {
    static constexpr bool kText = std::same_as<typename C::Logical, Text>;
    std::vector<typename C::Storage> values; // of text: where each string ends
    std::string characters;
    void add(std::string_view v) requires kText {
      characters += v;
      values.push_back(static_cast<uint32_t>(characters.size()));
    }
    void add(typename C::Logical v) requires(!kText) {
      if constexpr (std::same_as<typename C::Storage, ShortString>) values.push_back(v);
      else values.push_back(static_cast<typename C::Storage>(v.raw));
    }
    /// Puts text into the layout of a column.
    void finish() {
      if constexpr (kText) {
        const auto header = static_cast<uint32_t>((values.size() + 1) * sizeof(uint32_t));
        for (uint32_t& end : values) end += header;
        values.insert(values.begin(), header);
        const size_t positions = values.size();
        values.resize(positions + (characters.size() + kTextPadding) / sizeof(uint32_t) + 1);
        std::memcpy(values.data() + positions, characters.data(), characters.size());
      }
    }
  };

public:
  /// A value for each column of the table, in their order.
  template <class... V>
  Rows& add(const V&... v) {
    static_assert(sizeof...(V) == columnCount<Table>);
    std::apply([&](auto&... column) { (column.add(v), ...); }, columns_);
    ++rows_;
    return *this;
  }
  TableView<Table> finish() {
    typename TableView<Table>::Pointers pointers;
    std::apply([&](auto&... column) {
      (column.finish(), ...);
      pointers = {column.values.data()...};
    }, columns_);
    return TableView<Table>::check(pointers, rows_);
  }

private:
  template <class... C>
  static std::tuple<Values<C>...> columnsOf(std::tuple<C...>);
  decltype(columnsOf(Table::columns())) columns_;
  uint64_t rows_ = 0;
};

template <class Table>
constexpr Key<Table> key(uint64_t raw) { return {raw}; }
constexpr Dec<2> money(uint64_t units) { return {units * 100}; }
constexpr Balance balance(uint64_t units) { return {static_cast<uint64_t>(Balance::kZero) + units * 100}; }
} // namespace

struct TinyTpch::Data {
  Rows<Region> region;
  Rows<Nation> nation;
  Rows<Supplier> supplier;
  Rows<Customer> customer;
  Rows<Part> part;
  Rows<Partsupp> partsupp;
  Rows<Orders> orders;
  Rows<Lineitem> lineitem;
};

TinyTpch::TinyTpch(Prices prices) {
  auto data = std::make_unique<Data>();

  for (uint64_t i = 0; i < kRegions.size(); ++i) data->region.add(key<Region>(i), RegionName::at(i));

  const auto nation = [&](uint64_t number, NationName name, RegionName region) { data->nation.add(key<Nation>(number), name, key<Region>(region.raw)); };
  enum : uint64_t { France, Germany, Brazil, Canada, Japan, SaudiArabia };
  nation(France, "FRANCE", "EUROPE");
  nation(Germany, "GERMANY", "EUROPE");
  nation(Brazil, "BRAZIL", "AMERICA");
  nation(Canada, "CANADA", "AMERICA");
  nation(Japan, "JAPAN", "ASIA");
  nation(SaudiArabia, "SAUDI ARABIA", "MIDDLE EAST");

  const auto supplier = [&](uint64_t number, uint64_t nation, std::string_view comment) {
    data->supplier.add(key<Supplier>(number), std::format("Supplier#{}", number), std::format("{} Main Street", number), key<Nation>(nation),
                       std::format("{}-555", 10 + nation), balance(1000 * number), comment);
  };
  supplier(1, Germany, "quick");
  supplier(2, France, "Customer has Complaints"); // not in Q16
  supplier(3, Brazil, "");
  supplier(4, Canada, "slow");
  supplier(5, Japan, "");
  supplier(6, SaudiArabia, "often late");

  const auto customer = [&](uint64_t number, ShortString segment, uint64_t nation, std::string_view phone, uint64_t units) {
    data->customer.add(key<Customer>(number), segment, std::format("Customer#{}", number), std::format("{} Side Street", number), key<Nation>(nation),
                       phone, balance(units), "");
  };
  customer(1, {"BUILDING"}, France, "16-1", 100);
  customer(2, {"AUTOMOBILE"}, Japan, "22-2", 200);
  customer(3, {"MACHINERY"}, Brazil, "12-3", 300);
  customer(4, {"BUILDING"}, Germany, "13-4", 1000); // has money and no orders: Q22
  customer(5, {"BUILDING"}, Brazil, "31-5", 500);

  data->part.add(key<Part>(1), "blue tomato", Mfgr("Manufacturer#1"), Brand("Brand#11"), PartType("PROMO PLATED BRASS"), 15_dec, Container("LG BOX"));
  data->part.add(key<Part>(2), "forest green", Mfgr("Manufacturer#1"), Brand("Brand#12"), PartType("ECONOMY ANODIZED STEEL"), 3_dec, Container("SM CASE"));
  data->part.add(key<Part>(3), "red", Mfgr("Manufacturer#2"), Brand("Brand#23"), PartType("SMALL BRUSHED TIN"), 10_dec, Container("MED BOX"));

  const auto partsupp = [&](uint64_t part, uint64_t supplier, uint64_t quantity, uint64_t units) {
    data->partsupp.add(key<Part>(part), key<Supplier>(supplier), Dec<0>{quantity}, money(units));
  };
  partsupp(1, 1, 100, 10); // the cheapest in Europe: Q2, Q11
  partsupp(1, 2, 100, 20);
  partsupp(2, 2, 10, 7);
  partsupp(2, 3, 10, 6);
  partsupp(2, 4, 1000, 5); // far more than was shipped: Q20
  partsupp(3, 5, 10, 8);

  const auto order = [&](uint64_t number, uint64_t customer, Date date, Char status, uint64_t units, Priority priority, std::string_view comment) {
    data->orders.add(key<Orders>(number), key<Customer>(customer), date, 0_dec, status, money(units), priority, comment);
  };
  order(1, 1, date(1995, 1, 10), {'O'}, 1000, "1-URGENT", "");
  order(2, 2, date(1994, 2, 1), {'F'}, 2500, "2-HIGH", "");
  order(3, 3, date(1995, 6, 1), {'O'}, 1400, "3-MEDIUM", "");
  order(4, 2, date(1993, 8, 1), {'F'}, 100, "3-MEDIUM", "a special kind of requests"); // not in Q13
  order(5, 1, date(1993, 11, 1), {'F'}, 300, "5-LOW", "");
  order(6, 5, date(1996, 1, 5), {'O'}, 35000, "5-LOW", "");
  order(7, 3, date(1992, 4, 1), {'F'}, 200, "1-URGENT", "");

  struct Shipping {
    Date shipped, promised, received;
    Shipmode mode = "TRUCK";
    Shipinstruct instruct = "NONE";
  };
  const auto lineitem = [&](uint64_t order, uint64_t part, uint64_t supplier, uint64_t quantity, uint64_t units, uint64_t percentOff, char returned,
                            const Shipping& s) {
    data->lineitem.add(s.shipped, Dec<2>{percentOff}, Dec<0>{quantity}, money(prices == Prices::Zero ? 0 : units), 0.02_dec, Char{static_cast<uint64_t>(returned)},
                       Char{s.shipped > date(1995, 6, 17) ? uint64_t{'O'} : uint64_t{'F'}}, key<Orders>(order), key<Part>(part),
                       key<Supplier>(supplier), s.promised, s.received, s.instruct, s.mode);
  };
  lineitem(1, 1, 1, 10, 1000, 5, 'N', {date(1995, 3, 20), date(1995, 4, 1), date(1995, 3, 25)});                                       // Q3, Q7
  lineitem(2, 3, 5, 5, 500, 6, 'N', {date(1994, 3, 1), date(1994, 3, 10), date(1994, 3, 20), "MAIL"});                                 // Q5, Q6, Q12
  lineitem(2, 2, 4, 20, 2000, 8, 'A', {date(1994, 5, 1), date(1994, 6, 1), date(1994, 5, 10)});                                        // Q20
  lineitem(3, 2, 3, 8, 800, 10, 'N', {date(1995, 9, 5), date(1995, 10, 1), date(1995, 9, 10), "AIR", "DELIVER IN PERSON"});            // Q8, Q9, Q19
  lineitem(3, 1, 1, 4, 400, 0, 'N', {date(1995, 9, 10), date(1995, 10, 1), date(1995, 9, 20)});                                        // Q14
  lineitem(3, 2, 4, 2, 200, 0, 'N', {date(1995, 7, 1), date(1995, 8, 1), date(1995, 7, 10)});
  lineitem(4, 3, 6, 1, 100, 0, 'A', {date(1993, 8, 10), date(1993, 8, 20), date(1993, 9, 1)});                                         // Q4
  lineitem(5, 1, 2, 3, 300, 1, 'R', {date(1993, 12, 1), date(1993, 12, 20), date(1993, 12, 10)});                                      // Q10
  for (uint64_t i = 0; i < 7; ++i)                                                                                                     // Q15, Q18, and Q17 because of the average
    lineitem(6, 3, i < 4 ? 5 : 6, 50, 5000, 0, 'N', {date(1996, 1, 20), date(1996, 3, 1), date(1996, 2, 1)});
  lineitem(7, 1, 6, 1, 100, 0, 'A', {date(1992, 5, 1), date(1992, 5, 10), date(1992, 5, 20)});                                         // Q21
  lineitem(7, 1, 5, 1, 100, 0, 'A', {date(1992, 5, 1), date(1992, 6, 10), date(1992, 5, 20)});

  view_ = {data->region.finish(), data->nation.finish(), data->supplier.finish(), data->customer.finish(),
           data->part.finish(), data->partsupp.finish(), data->orders.finish(), data->lineitem.finish()};
  data_ = std::move(data);
}

TinyTpch::~TinyTpch() = default;

} // namespace umb

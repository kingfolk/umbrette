#pragma once
// A database with 17 lineitems in which every query finds something with its first parameter set. So all of its
// pipelines have rows that pass the filters and reach generated code, but running them takes hardly any time.
#include <memory>

#include "queries/program.h"

namespace umb {

class TinyTpch {
public:
  enum class Prices { Usual, Zero }; // with Zero, every l_extendedprice is 0
  explicit TinyTpch(Prices prices = Prices::Usual);
  ~TinyTpch();
  /// Must not outlive this object.
  const Tpch& view() const { return view_; }
  std::array<TableData, kTables.size()> data() const { return tableData(view_); }

private:
  struct Data;
  std::unique_ptr<const Data> data_;
  Tpch view_;
};

} // namespace umb

#include "queries/program.h"

namespace umb {

TpchColumns& TpchColumns::operator|=(const TpchColumns& o) {
  region |= o.region;
  nation |= o.nation;
  supplier |= o.supplier;
  customer |= o.customer;
  part |= o.part;
  partsupp |= o.partsupp;
  orders |= o.orders;
  lineitem |= o.lineitem;
  return *this;
}

TpchFiles::TpchFiles(const std::filesystem::path& dir, const TpchColumns& c)
    : region_(dir, c.region), nation_(dir, c.nation), supplier_(dir, c.supplier), customer_(dir, c.customer), part_(dir, c.part),
      partsupp_(dir, c.partsupp), orders_(dir, c.orders), lineitem_(dir, c.lineitem) {}

Tpch TpchFiles::view() const {
  return {region_.view(), nation_.view(), supplier_.view(), customer_.view(),
          part_.view(),   partsupp_.view(), orders_.view(), lineitem_.view()};
}

std::span<const Query> tpchQueries() {
  static const Query kQueries[]{q1(), q3(), q6()};
  return kQueries;
}

} // namespace umb

#pragma once
// Synthetic dataset used by the CLI and the benchmarks. Shaped like a sales
// fact table: a monotonic key, a low-cardinality region and status, a skewed
// customer id and a numeric measure. That shape is what makes the storage
// features observable — the low-cardinality columns dictionary-compress, the
// key delta-compresses, and a region predicate prunes whole units.
#include <random>
#include <string>
#include <vector>

#include "../cell/cell.h"
#include "../format/schema.h"

namespace strata {

inline Schema OrdersSchema() {
  Schema s;
  s.Add("order_id", Type::kInt64);
  s.Add("customer_id", Type::kInt64);
  s.Add("ts", Type::kInt64);
  s.Add("region", Type::kString);
  s.Add("status", Type::kString);
  s.Add("amount", Type::kDouble);
  return s;
}

inline const std::vector<std::string>& Regions() {
  static const std::vector<std::string> r = {
      "us-ashburn-1", "us-phoenix-1", "eu-frankfurt-1", "ap-tokyo-1",
      "uk-london-1",  "ca-toronto-1", "sa-saopaulo-1",  "ap-sydney-1"};
  return r;
}

inline const std::vector<std::string>& Statuses() {
  static const std::vector<std::string> s = {"PENDING", "ACTIVE", "SHIPPED", "CLOSED",
                                             "CANCELLED"};
  return s;
}

// Rows are generated in region-major order so that a compression unit tends to
// hold a single region. Real fact tables cluster this way after a bulk load,
// and it is the clustering that zone maps exploit.
inline LoadBatch GenerateOrders(uint64_t rows, uint64_t seed = 42) {
  const Schema s = OrdersSchema();
  LoadBatch b;
  b.rows = size_t(rows);
  b.i64.assign(s.size(), {});
  b.f64.assign(s.size(), {});
  b.str.assign(s.size(), {});

  std::mt19937_64 rng(seed);
  const auto& regions = Regions();
  const auto& statuses = Statuses();
  const uint64_t per_region = std::max<uint64_t>(1, rows / regions.size());

  b.i64[0].reserve(rows);
  b.i64[1].reserve(rows);
  b.i64[2].reserve(rows);
  b.str[3].reserve(rows);
  b.str[4].reserve(rows);
  b.f64[5].reserve(rows);

  int64_t ts = 1'767'225'600;  // 2026-01-01T00:00:00Z
  for (uint64_t i = 0; i < rows; i++) {
    b.i64[0].push_back(int64_t(i));
    b.i64[1].push_back(int64_t(1 + (rng() % 10000)));
    ts += int64_t(rng() % 5);
    b.i64[2].push_back(ts);
    b.str[3].push_back(regions[size_t((i / per_region) % regions.size())]);
    b.str[4].push_back(statuses[size_t(rng() % statuses.size())]);
    b.f64[5].push_back(double(rng() % 1'000'000) / 100.0);
  }
  return b;
}

}  // namespace strata

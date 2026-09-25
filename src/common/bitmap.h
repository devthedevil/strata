#pragma once
#include <cstdint>
#include <cstring>
#include <vector>

namespace strata {

// Fixed-size bitmap over extent ordinals. Two uses: the per-segment change
// bitmap that drives incremental backup, and null masks inside a column chunk.
class Bitmap {
 public:
  Bitmap() = default;
  explicit Bitmap(size_t bits) { Resize(bits); }

  void Resize(size_t bits) {
    bits_ = bits;
    w_.assign((bits + 63) / 64, 0);
  }
  size_t bits() const { return bits_; }
  void Clear() { std::fill(w_.begin(), w_.end(), 0ull); }

  void Set(size_t i) { w_[i >> 6] |= (1ull << (i & 63)); }
  void Reset(size_t i) { w_[i >> 6] &= ~(1ull << (i & 63)); }
  bool Test(size_t i) const { return (w_[i >> 6] >> (i & 63)) & 1ull; }

  size_t CountSet() const {
    size_t n = 0;
    for (uint64_t x : w_) n += size_t(__builtin_popcountll(x));
    return n;
  }

  const std::vector<uint64_t>& words() const { return w_; }
  std::vector<uint64_t>* mutable_words() { return &w_; }

 private:
  size_t bits_ = 0;
  std::vector<uint64_t> w_;
};

}  // namespace strata

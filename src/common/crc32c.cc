#include "crc32c.h"

namespace strata {
namespace {

// Software table. Built once at first use; the hardware crc32 instruction is
// deliberately not used so the build stays portable across x86 and ARM CI.
struct Table {
  uint32_t t[8][256];
  Table() {
    const uint32_t kPoly = 0x82f63b78u;  // reversed Castagnoli polynomial
    for (uint32_t i = 0; i < 256; i++) {
      uint32_t c = i;
      for (int k = 0; k < 8; k++) c = (c & 1) ? (kPoly ^ (c >> 1)) : (c >> 1);
      t[0][i] = c;
    }
    // Slicing-by-8 derivative tables.
    for (uint32_t i = 0; i < 256; i++) {
      uint32_t c = t[0][i];
      for (int s = 1; s < 8; s++) {
        c = t[0][c & 0xff] ^ (c >> 8);
        t[s][i] = c;
      }
    }
  }
};

const Table& Tab() { static const Table t; return t; }

}  // namespace

uint32_t Crc32c(const void* data, size_t n, uint32_t seed) {
  const Table& tb = Tab();
  const uint8_t* p = static_cast<const uint8_t*>(data);
  uint32_t c = ~seed;

  while (n >= 8) {
    c ^= uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
    c = tb.t[7][c & 0xff] ^ tb.t[6][(c >> 8) & 0xff] ^
        tb.t[5][(c >> 16) & 0xff] ^ tb.t[4][(c >> 24) & 0xff] ^
        tb.t[3][p[4]] ^ tb.t[2][p[5]] ^ tb.t[1][p[6]] ^ tb.t[0][p[7]];
    p += 8; n -= 8;
  }
  while (n--) c = tb.t[0][(c ^ *p++) & 0xff] ^ (c >> 8);
  return ~c;
}

}  // namespace strata

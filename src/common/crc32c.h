#pragma once
#include <cstddef>
#include <cstdint>

namespace strata {
// CRC-32C (Castagnoli). Every persisted block carries one, so that a torn or
// bit-rotted read is reported as corruption instead of being handed to the
// scan engine as plausible-looking garbage.
uint32_t Crc32c(const void* data, size_t n, uint32_t seed = 0);
}  // namespace strata

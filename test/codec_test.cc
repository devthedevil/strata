#include "../src/compress/codec.h"
#include "../src/common/crc32c.h"
#include "harness.h"

#include <random>

using namespace strata;

namespace {

std::vector<int64_t> RoundTripI64(const std::vector<int64_t>& in, Encoding* e) {
  std::vector<uint8_t> bytes = EncodeInt64(in, e);
  std::vector<int64_t> out;
  Status s = DecodeInt64(*e, Slice(bytes), in.size(), &out);
  CHECK_TRUE(s.ok());
  return out;
}

}  // namespace

TEST(BitPackRoundTripsEveryWidth) {
  std::mt19937_64 rng(7);
  for (int w = 0; w <= 64; w++) {
    const size_t n = 257;  // deliberately not a multiple of 8
    std::vector<uint64_t> vals(n);
    const uint64_t mask = (w == 64) ? ~0ull : (w == 0 ? 0ull : ((1ull << w) - 1));
    for (size_t i = 0; i < n; i++) vals[i] = rng() & mask;

    std::vector<uint8_t> packed;
    BitPack(&packed, vals.data(), n, w);
    CHECK_EQ(packed.size(), BitPackedSize(n, w));

    std::vector<uint64_t> got(n, 0xdeadbeef);
    CHECK_TRUE(BitUnpack(Slice(packed), got.data(), n, w));
    for (size_t i = 0; i < n; i++) CHECK_EQ(got[i], vals[i]);
  }
}

TEST(BitUnpackRejectsTruncatedInput) {
  std::vector<uint64_t> vals{1, 2, 3, 4, 5, 6, 7, 8};
  std::vector<uint8_t> packed;
  BitPack(&packed, vals.data(), vals.size(), 5);
  packed.pop_back();
  std::vector<uint64_t> got(vals.size());
  CHECK_FALSE(BitUnpack(Slice(packed), got.data(), vals.size(), 5));
}

TEST(ConstantColumnCostsAlmostNothing) {
  std::vector<int64_t> v(8192, 42);
  Encoding e;
  std::vector<uint8_t> bytes = EncodeInt64(v, &e);
  // A run-length or zero-width frame of reference must beat 64 KiB of raw by
  // three orders of magnitude; this is the case HCC exists for.
  CHECK_TRUE(bytes.size() < 64);
  std::vector<int64_t> out;
  CHECK_OK(DecodeInt64(e, Slice(bytes), v.size(), &out));
  CHECK_TRUE(out == v);
}

TEST(NarrowRangeColumnPicksFrameOfReference) {
  std::vector<int64_t> v;
  std::mt19937_64 rng(1);
  for (int i = 0; i < 4096; i++) v.push_back(1'000'000 + int64_t(rng() % 100));
  Encoding e;
  std::vector<uint8_t> bytes = EncodeInt64(v, &e);
  CHECK_TRUE(e == Encoding::kI64For);
  CHECK_TRUE(bytes.size() < v.size() * 2);  // 7 bits per value, not 64
  std::vector<int64_t> out;
  CHECK_OK(DecodeInt64(e, Slice(bytes), v.size(), &out));
  CHECK_TRUE(out == v);
}

TEST(MonotonicColumnPicksDelta) {
  std::vector<int64_t> v;
  int64_t t = 1'700'000'000;
  for (int i = 0; i < 4096; i++) { t += 1 + (i % 3); v.push_back(t); }
  Encoding e;
  std::vector<uint8_t> bytes = EncodeInt64(v, &e);
  CHECK_TRUE(e == Encoding::kI64Delta);
  CHECK_TRUE(bytes.size() < 2048);
  std::vector<int64_t> out;
  CHECK_OK(DecodeInt64(e, Slice(bytes), v.size(), &out));
  CHECK_TRUE(out == v);
}

TEST(RandomInt64SurvivesRoundTripIncludingExtremes) {
  std::mt19937_64 rng(99);
  std::vector<int64_t> v{INT64_MIN, INT64_MAX, 0, -1, 1};
  for (int i = 0; i < 2000; i++) v.push_back(int64_t(rng()));
  Encoding e;
  std::vector<int64_t> out = RoundTripI64(v, &e);
  CHECK_TRUE(out == v);
}

TEST(DeltaHandlesOverflowingRange) {
  // Successive deltas here exceed the signed range; the encoder uses wrapping
  // arithmetic and the decoder must undo it exactly.
  std::vector<int64_t> v{INT64_MIN, INT64_MAX, INT64_MIN, INT64_MAX};
  Encoding e;
  std::vector<int64_t> out = RoundTripI64(v, &e);
  CHECK_TRUE(out == v);
}

TEST(LowCardinalityStringsPickDictionary) {
  const char* regions[] = {"us-ashburn-1", "us-phoenix-1", "eu-frankfurt-1", "ap-tokyo-1"};
  std::vector<std::string> v;
  for (int i = 0; i < 8192; i++) v.push_back(regions[i % 4]);
  Encoding e;
  std::vector<uint8_t> bytes = EncodeString(v, &e);
  CHECK_TRUE(e == Encoding::kStrDict);
  CHECK_TRUE(bytes.size() < 2200);  // 2 bits per row plus the dictionary
  std::vector<std::string> out;
  CHECK_OK(DecodeString(e, Slice(bytes), v.size(), &out));
  CHECK_TRUE(out == v);
}

TEST(HighCardinalityStringsFallBackToRaw) {
  std::vector<std::string> v;
  for (int i = 0; i < 2000; i++) v.push_back("row-" + std::to_string(i) + "-unique");
  Encoding e;
  std::vector<uint8_t> bytes = EncodeString(v, &e);
  CHECK_TRUE(e == Encoding::kStrRaw);
  std::vector<std::string> out;
  CHECK_OK(DecodeString(e, Slice(bytes), v.size(), &out));
  CHECK_TRUE(out == v);
}

TEST(EmptyAndSingleValueColumnsWork) {
  Encoding e;
  std::vector<int64_t> empty;
  auto b = EncodeInt64(empty, &e);
  std::vector<int64_t> out;
  CHECK_OK(DecodeInt64(e, Slice(b), 0, &out));
  CHECK_EQ(out.size(), size_t(0));

  std::vector<int64_t> one{7};
  auto b2 = EncodeInt64(one, &e);
  CHECK_OK(DecodeInt64(e, Slice(b2), 1, &out));
  CHECK_EQ(out.size(), size_t(1));
  CHECK_EQ(out[0], int64_t(7));
}

TEST(DoubleColumnRoundTripsAndCompressesRuns) {
  std::vector<double> v(4096, 3.5);
  Encoding e;
  auto bytes = EncodeDouble(v, &e);
  CHECK_TRUE(e == Encoding::kF64Rle);
  CHECK_TRUE(bytes.size() < 64);
  std::vector<double> out;
  CHECK_OK(DecodeDouble(e, Slice(bytes), v.size(), &out));
  CHECK_TRUE(out == v);
}

TEST(TruncatedPayloadIsReportedAsCorruption) {
  std::vector<int64_t> v;
  for (int i = 0; i < 100; i++) v.push_back(i * 31);
  Encoding e;
  auto bytes = EncodeInt64(v, &e);
  bytes.resize(bytes.size() / 2);
  std::vector<int64_t> out;
  CHECK_CODE(DecodeInt64(e, Slice(bytes), v.size(), &out), Code::kCorruption);
}

TEST(DictionaryCodeOutOfRangeIsReportedAsCorruption) {
  // Hand-build a dictionary chunk whose codes point past the end of the
  // dictionary. A scan must report corruption rather than index out of bounds,
  // because this payload can arrive from a bit-rotted disk block.
  std::vector<uint8_t> bad;
  PutU32(&bad, 2);              // dictionary holds two entries
  PutString(&bad, "a");
  PutString(&bad, "b");
  PutU8(&bad, 2);               // two-bit codes
  std::vector<uint64_t> codes{3, 3, 3, 3};  // code 3 does not exist
  BitPack(&bad, codes.data(), codes.size(), 2);

  std::vector<std::string> out;
  CHECK_CODE(DecodeString(Encoding::kStrDict, Slice(bad), 4, &out), Code::kCorruption);
}

TEST(DictionaryWithTruncatedEntryIsReportedAsCorruption) {
  std::vector<uint8_t> bad;
  PutU32(&bad, 5);              // claims five entries but supplies none
  std::vector<std::string> out;
  CHECK_CODE(DecodeString(Encoding::kStrDict, Slice(bad), 4, &out), Code::kCorruption);
}

TEST(Crc32cMatchesKnownVectors) {
  // Castagnoli check values.
  CHECK_EQ(Crc32c("", 0), 0u);
  CHECK_EQ(Crc32c("a", 1), 0xc1d04330u);
  CHECK_EQ(Crc32c("123456789", 9), 0xe3069283u);
  std::string z(32, '\0');
  CHECK_EQ(Crc32c(z.data(), z.size()), 0x8a9136aau);
}

TEST(Crc32cDetectsSingleBitFlip) {
  std::string s(4096, 'x');
  uint32_t a = Crc32c(s.data(), s.size());
  s[1234] ^= 0x01;
  CHECK_TRUE(Crc32c(s.data(), s.size()) != a);
}

TEST_MAIN("codec")

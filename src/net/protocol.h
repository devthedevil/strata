#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "../cell/cell.h"
#include "../common/slice.h"
#include "../common/status.h"
#include "../scan/scan.h"

namespace strata {

// Every frame is [u32 length][u8 type][payload]. The length prefix is bounded
// so that a hostile or confused peer cannot make the cell allocate arbitrarily.
constexpr uint32_t kMaxFrame = 64u << 20;

enum class MsgType : uint8_t {
  kPing = 1,
  kStatus = 2,
  kListSegments = 3,
  kCreateSegment = 4,
  kDropSegment = 5,
  kDescribeSegment = 6,
  kLoad = 7,
  kCreateFile = 8,
  kScan = 9,
  kBackupPlan = 10,
  kFetchExtent = 11,
  kMetrics = 12,
  kFailpoint = 13,
  kLogLevel = 14,
};

const char* MsgTypeName(MsgType t);

// A reply always begins with the status, so a client can classify a failure
// without knowing which request produced it.
void EncodeStatus(std::vector<uint8_t>* o, const Status& s);
Status DecodeStatus(Reader* r);

void EncodeScanRequest(std::vector<uint8_t>* o, const ScanRequest& req);
Status DecodeScanRequest(Reader* r, ScanRequest* out);

void EncodeScanResult(std::vector<uint8_t>* o, const ScanResult& res);
Status DecodeScanResult(Reader* r, ScanResult* out);

void EncodeLoadBatch(std::vector<uint8_t>* o, const std::string& segment,
                     const Schema& s, const LoadBatch& b);
Status DecodeLoadBatch(Reader* r, std::string* segment, Schema* s, LoadBatch* b);

void EncodeSegmentMeta(std::vector<uint8_t>* o, const SegmentMeta& m);
Status DecodeSegmentMeta(Reader* r, SegmentMeta* out);

}  // namespace strata

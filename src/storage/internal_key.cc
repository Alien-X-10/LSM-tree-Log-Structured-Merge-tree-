#include "lsm/internal_key.h"

#include <algorithm>
#include <cassert>

#include "lsm/coding.h"

namespace lsm {

uint64_t PackInternalKeyTag(uint64_t seq_no, uint8_t raw_op) noexcept {
  assert(seq_no <= kMaxSequenceNumber);
  return (seq_no << 8) | static_cast<uint64_t>(raw_op);
}

void AppendInternalKey(std::string* dst,
                       std::string_view user_key,
                       uint64_t seq_no,
                       uint8_t raw_op) {
  if (!user_key.empty()) {
    dst->append(user_key.data(), user_key.size());
  }
  PutFixed64(dst, PackInternalKeyTag(seq_no, raw_op));
}

void AppendInternalKey(std::string* dst, const InternalKey& key) {
  AppendInternalKey(dst, key.user_key, key.seq_no,
                    static_cast<uint8_t>(key.op_type));
}

std::string EncodeInternalKey(std::string_view user_key,
                              uint64_t seq_no,
                              uint8_t raw_op) {
  std::string out;
  out.reserve(user_key.size() + kInternalKeyTagSize);
  AppendInternalKey(&out, user_key, seq_no, raw_op);
  return out;
}

std::string MakeLookupInternalKey(std::string_view user_key,
                                  uint64_t snapshot_seq) {
  const uint64_t clamped_seq = std::min(snapshot_seq, kMaxSequenceNumber);
  return EncodeInternalKey(user_key, clamped_seq, kLookupOpType);
}

std::string_view ExtractUserKey(std::string_view encoded) noexcept {
  assert(encoded.size() >= kInternalKeyTagSize);
  return encoded.substr(0, encoded.size() - kInternalKeyTagSize);
}

bool DecodeInternalKeyRaw(std::string_view encoded,
                          std::string_view* user_key,
                          uint64_t* seq_no,
                          uint8_t* raw_op) noexcept {
  if (encoded.size() < kInternalKeyTagSize) {
    return false;
  }
  const size_t user_len = encoded.size() - kInternalKeyTagSize;
  const uint64_t tag = DecodeFixed64(encoded.data() + user_len);
  if (user_key != nullptr) {
    *user_key = encoded.substr(0, user_len);
  }
  if (seq_no != nullptr) {
    *seq_no = tag >> 8;
  }
  if (raw_op != nullptr) {
    *raw_op = static_cast<uint8_t>(tag & 0xFFu);
  }
  return true;
}

bool DecodeInternalKey(std::string_view encoded, InternalKey* out) noexcept {
  if (out == nullptr) {
    return false;
  }
  std::string_view user_key;
  uint64_t seq_no = 0;
  uint8_t raw_op = 0;
  if (!DecodeInternalKeyRaw(encoded, &user_key, &seq_no, &raw_op)) {
    return false;
  }
  out->user_key = user_key;
  out->seq_no = seq_no;
  out->op_type = static_cast<OpType>(raw_op);
  return true;
}

int CompareInternalKeyRaw(std::string_view user_key_a,
                          uint64_t seq_a,
                          uint8_t raw_op_a,
                          std::string_view user_key_b,
                          uint64_t seq_b,
                          uint8_t raw_op_b) noexcept {
  const int user_cmp = user_key_a.compare(user_key_b);
  if (user_cmp != 0) {
    return user_cmp;
  }
  if (seq_a > seq_b) {
    return -1;
  }
  if (seq_a < seq_b) {
    return 1;
  }
  if (raw_op_a > raw_op_b) {
    return -1;
  }
  if (raw_op_a < raw_op_b) {
    return 1;
  }
  return 0;
}

int CompareInternalKey(const InternalKey& a, const InternalKey& b) noexcept {
  return CompareInternalKeyRaw(a.user_key, a.seq_no,
                               static_cast<uint8_t>(a.op_type), b.user_key,
                               b.seq_no, static_cast<uint8_t>(b.op_type));
}

int CompareEncodedInternalKey(std::string_view encoded_a,
                              std::string_view encoded_b) noexcept {
  std::string_view uk_a;
  std::string_view uk_b;
  uint64_t seq_a = 0;
  uint64_t seq_b = 0;
  uint8_t op_a = 0;
  uint8_t op_b = 0;
  const bool ok_a = DecodeInternalKeyRaw(encoded_a, &uk_a, &seq_a, &op_a);
  const bool ok_b = DecodeInternalKeyRaw(encoded_b, &uk_b, &seq_b, &op_b);
  assert(ok_a && ok_b);
  (void)ok_a;
  (void)ok_b;
  return CompareInternalKeyRaw(uk_a, seq_a, op_a, uk_b, seq_b, op_b);
}

int InternalKeyComparator::operator()(const InternalKey& a,
                                      const InternalKey& b) const noexcept {
  return CompareInternalKey(a, b);
}

}  // namespace lsm

#pragma once

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include <unistd.h>

#include "lsm/coding.h"

namespace lsm::crash {

enum class EventType : uint8_t {
  kIntent = 1,
  kAck = 2,
  kPhase = 3,
};

enum class WireOp : uint8_t {
  kNone = 0,
  kPut = 1,
  kDelete = 2,
};

// Fixed little-endian binary frame header:
// [event_type:1 | op_type:1 | key_len:4 | val_len:4 | counter_a:8 | counter_b:8]
inline constexpr size_t kFrameHeaderSize = 26;
inline constexpr uint32_t kMaxFrameKeyLen = 4096;
inline constexpr uint32_t kMaxFrameValLen = 64u * 1024u;
inline constexpr uint32_t kValueMagic = 0x564D3431u;  // "VM41"

struct Frame {
  EventType type{EventType::kIntent};
  WireOp op{WireOp::kNone};
  uint64_t counter_a{0};
  uint64_t counter_b{0};
  std::string key;
  std::string value;
};

inline std::string EncodeFrame(EventType type,
                               WireOp op,
                               std::string_view key,
                               std::string_view value,
                               uint64_t counter_a = 0,
                               uint64_t counter_b = 0) {
  std::string buf;
  buf.reserve(kFrameHeaderSize + key.size() + value.size());
  buf.push_back(static_cast<char>(type));
  buf.push_back(static_cast<char>(op));
  PutFixed32(&buf, static_cast<uint32_t>(key.size()));
  PutFixed32(&buf, static_cast<uint32_t>(value.size()));
  PutFixed64(&buf, counter_a);
  PutFixed64(&buf, counter_b);
  if (!key.empty()) {
    buf.append(key.data(), key.size());
  }
  if (!value.empty()) {
    buf.append(value.data(), value.size());
  }
  return buf;
}

inline bool DecodeFrameHeader(const char* data,
                              EventType* type_out,
                              WireOp* op_out,
                              uint32_t* key_len_out,
                              uint32_t* val_len_out,
                              uint64_t* counter_a_out,
                              uint64_t* counter_b_out) noexcept {
  const uint8_t raw_type = static_cast<uint8_t>(data[0]);
  const uint8_t raw_op = static_cast<uint8_t>(data[1]);
  if (raw_type < static_cast<uint8_t>(EventType::kIntent) ||
      raw_type > static_cast<uint8_t>(EventType::kPhase)) {
    return false;
  }
  if (raw_op > static_cast<uint8_t>(WireOp::kDelete)) {
    return false;
  }
  const uint32_t key_len = DecodeFixed32(data + 2);
  const uint32_t val_len = DecodeFixed32(data + 6);
  if (key_len > kMaxFrameKeyLen || val_len > kMaxFrameValLen) {
    return false;
  }
  *type_out = static_cast<EventType>(raw_type);
  *op_out = static_cast<WireOp>(raw_op);
  *key_len_out = key_len;
  *val_len_out = val_len;
  *counter_a_out = DecodeFixed64(data + 10);
  *counter_b_out = DecodeFixed64(data + 18);
  return true;
}

inline bool WriteAllFd(int fd, const char* data, size_t len) noexcept {
  size_t total = 0;
  while (total < len) {
    const ssize_t n = ::write(fd, data + total, len - total);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false;
    }
    if (n == 0) {
      return false;
    }
    total += static_cast<size_t>(n);
  }
  return true;
}

// Self-verifying value layout (explicit little-endian):
// [magic:4 | crc32c:4 | payload_len:4 | payload_bytes...]
inline std::string MakeCheckedValue(size_t payload_len, uint64_t rng_state) {
  std::string out;
  out.resize(12u + payload_len);
  EncodeFixed32(out.data(), kValueMagic);
  EncodeFixed32(out.data() + 8, static_cast<uint32_t>(payload_len));
  uint64_t x = rng_state ^ 0x9E3779B97F4A7C15ULL;
  for (size_t i = 0; i < payload_len; ++i) {
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    out[12u + i] = static_cast<char>((x * 0x2545F4914F6CDD1DULL) >> 56);
  }
  const uint32_t crc = Crc32c(out.data() + 8, 4u + payload_len);
  EncodeFixed32(out.data() + 4, crc);
  return out;
}

inline bool VerifyCheckedValue(std::string_view val) noexcept {
  if (val.size() < 12u) {
    return false;
  }
  if (DecodeFixed32(val.data()) != kValueMagic) {
    return false;
  }
  const uint32_t stored_crc = DecodeFixed32(val.data() + 4);
  const uint32_t payload_len = DecodeFixed32(val.data() + 8);
  if (12u + static_cast<size_t>(payload_len) != val.size()) {
    return false;
  }
  const uint32_t computed_crc = Crc32c(val.data() + 8, 4u + payload_len);
  return stored_crc == computed_crc;
}

inline std::string MakeShardKey(int writer_id, int key_idx) {
  return "k_w" + std::to_string(writer_id) + "_" + std::to_string(key_idx);
}

}  // namespace lsm::crash

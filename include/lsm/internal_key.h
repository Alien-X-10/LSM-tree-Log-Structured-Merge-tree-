#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "lsm/wal.h"

namespace lsm {

/// Byte length of the encoded `(seq_no << 8) | op_type` trailer in an InternalKey.
inline constexpr size_t kInternalKeyTagSize = 8;

/// Maximum sequence number encodable in the upper 56 bits of an InternalKey tag.
inline constexpr uint64_t kMaxSequenceNumber = (1ULL << 56) - 1ULL;

/// Lookup sentinel op_type that sorts strictly before all real mutations (`kPut`,
/// `kDelete`) at the same `(user_key, seq_no)`.
inline constexpr uint8_t kLookupOpType = 0xFFu;

/// Versioned key view identifying a mutation stored in MemTables and SSTables.
struct InternalKey {
  std::string_view user_key;
  uint64_t seq_no{0};
  OpType op_type{OpType::kPut};
};

/// Packs a 56-bit sequence number and 8-bit op_type into a 64-bit tag.
/// Ordering tags descending orders `seq_no` DESC then `op_type` DESC.
[[nodiscard]] uint64_t PackInternalKeyTag(uint64_t seq_no,
                                          uint8_t raw_op) noexcept;

/// Appends the canonical binary/NUL-safe encoded InternalKey
/// `[user_key | packed_tag:8 (LE)]` to `*dst`.
void AppendInternalKey(std::string* dst,
                       std::string_view user_key,
                       uint64_t seq_no,
                       uint8_t raw_op);

/// Appends the canonical encoded representation of `key` to `*dst`.
void AppendInternalKey(std::string* dst, const InternalKey& key);

/// Returns the canonical encoded InternalKey `[user_key | packed_tag:8 (LE)]`.
[[nodiscard]] std::string EncodeInternalKey(std::string_view user_key,
                                            uint64_t seq_no,
                                            uint8_t raw_op);

/// Builds the canonical seek key `(user_key, min(snapshot_seq, kMaxSequenceNumber),
/// kLookupOpType)` used to locate the newest entry visible at `snapshot_seq`.
[[nodiscard]] std::string MakeLookupInternalKey(std::string_view user_key,
                                                uint64_t snapshot_seq);

/// Extracts the `user_key` portion from an encoded InternalKey.
/// Precondition: `encoded.size() >= kInternalKeyTagSize`.
[[nodiscard]] std::string_view ExtractUserKey(std::string_view encoded) noexcept;

/// Decodes a canonical encoded InternalKey into `*out`.
/// Returns false if `encoded.size() < kInternalKeyTagSize`.
[[nodiscard]] bool DecodeInternalKey(std::string_view encoded,
                                     InternalKey* out) noexcept;

/// Decodes a canonical encoded InternalKey into raw `(user_key, seq_no, raw_op)`.
/// Returns false if `encoded.size() < kInternalKeyTagSize`.
[[nodiscard]] bool DecodeInternalKeyRaw(std::string_view encoded,
                                        std::string_view* user_key,
                                        uint64_t* seq_no,
                                        uint8_t* raw_op) noexcept;

/// Canonical ordering over decoded internal keys:
///   1. `user_key` ascending (unsigned byte lexicographical order)
///   2. `seq_no` descending (newest version first)
///   3. `op_type` descending (deterministic tie-breaker; `kLookupOpType` sorts first)
[[nodiscard]] int CompareInternalKey(const InternalKey& a,
                                     const InternalKey& b) noexcept;

/// Canonical ordering over raw `(user_key, seq_no, raw_op)` tuples.
[[nodiscard]] int CompareInternalKeyRaw(std::string_view user_key_a,
                                        uint64_t seq_a,
                                        uint8_t raw_op_a,
                                        std::string_view user_key_b,
                                        uint64_t seq_b,
                                        uint8_t raw_op_b) noexcept;

/// Canonical ordering over two encoded InternalKeys `[user_key | packed_tag:8]`.
[[nodiscard]] int CompareEncodedInternalKey(std::string_view encoded_a,
                                            std::string_view encoded_b) noexcept;

/// Functor wrapper matching the canonical InternalKey ordering.
/// Also compares Arena-encoded MemTable entries (`[ikey_len:4 | ikey | ...]`).
struct InternalKeyComparator {
  [[nodiscard]] int operator()(const InternalKey& a,
                               const InternalKey& b) const noexcept;

  [[nodiscard]] int operator()(const char* encoded_a,
                               const char* encoded_b) const noexcept;
};

}  // namespace lsm

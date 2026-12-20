#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

#include "lsm/status.h"
#include "lsm/wal.h"

namespace lsm {

/// Versioned key view identifying a mutation stored in the MemTable.
struct InternalKey {
  std::string_view user_key;
  uint64_t seq_no{0};
  OpType op_type{OpType::kPut};
};

/// Strict weak ordering over internal keys:
///   1. `user_key` ascending (lexicographical byte order)
///   2. `seq_no` descending (newest version first for snapshot lookups)
///   3. `op_type` as deterministic tie-breaker
struct InternalKeyComparator {
  /// Compares two decoded internal keys.
  /// Returns < 0 if `a < b`, 0 if equivalent, > 0 if `a > b`.
  [[nodiscard]] int operator()(const InternalKey& a,
                               const InternalKey& b) const noexcept;

  /// Compares two length-prefixed MemTable entries encoded in Arena storage.
  /// Returns < 0 if `encoded_a < encoded_b`, 0 if equivalent, > 0 otherwise.
  [[nodiscard]] int operator()(const char* encoded_a,
                               const char* encoded_b) const noexcept;
};

/// In-memory sorted write buffer backed by an Arena and lock-free SkipList.
///
/// Supports single-writer mutation insertion (`Add`) alongside concurrent
/// multi-reader MVCC snapshot lookups (`Get`).
class MemTable {
 public:
  MemTable();
  MemTable(const MemTable&) = delete;
  MemTable& operator=(const MemTable&) = delete;
  MemTable(MemTable&&) = delete;
  MemTable& operator=(MemTable&&) = delete;
  ~MemTable();

  /// Inserts a versioned mutation or tombstone into the MemTable.
  /// Precondition: external single-writer synchronization.
  [[nodiscard]] Status Add(uint64_t seq_no,
                           OpType op_type,
                           std::string_view user_key,
                           std::string_view value);

  /// Performs an MVCC snapshot lookup for `user_key` visible at `snapshot_seq`.
  ///
  /// Searches for the newest entry with `entry.user_key == user_key` and
  /// `entry.seq_no <= snapshot_seq`:
  /// - Returns `Status::Ok()` with `*value` populated if the entry is `OpType::kPut`.
  /// - Returns `Status::NotFound()` if the entry is `OpType::kDelete` (tombstone)
  ///   or no visible entry exists.
  [[nodiscard]] Status Get(std::string_view user_key,
                           uint64_t snapshot_seq,
                           std::string* value) const;

  /// Returns the approximate heap memory usage of the underlying Arena (bytes).
  [[nodiscard]] size_t ApproximateMemoryUsage() const noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace lsm

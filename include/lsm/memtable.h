#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

#include "lsm/internal_key.h"
#include "lsm/iterator.h"
#include "lsm/status.h"
#include "lsm/wal.h"

namespace lsm {

/// In-memory sorted write buffer backed by an Arena and lock-free SkipList.
///
/// Supports single-writer mutation insertion (`Add`) alongside concurrent
/// multi-reader MVCC snapshot lookups (`Get`) and scans (`NewIterator`).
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
                           std::string* value,
                           bool* is_tombstone = nullptr) const;

  /// Returns an internal iterator yielding canonical encoded InternalKeys.
  /// Caller must keep this MemTable alive for the lifetime of the iterator.
  [[nodiscard]] std::unique_ptr<InternalIterator> NewIterator() const;

  /// Returns the approximate heap memory usage of the underlying Arena (bytes).
  [[nodiscard]] size_t ApproximateMemoryUsage() const noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace lsm

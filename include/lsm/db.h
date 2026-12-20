#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "lsm/iterator.h"
#include "lsm/status.h"
#include "lsm/wal.h"

namespace lsm {

/// Database-wide configuration options passed to `DB::Open()`.
struct Options {
  /// Creates the database directory and WAL if they do not already exist.
  bool create_if_missing{true};
  /// Default durability mode used by the WAL writer.
  SyncMode wal_sync_mode{SyncMode::kSync};
  /// Approximate active MemTable size threshold triggering an automatic SSTable flush.
  size_t memtable_size_bytes{4u * 1024u * 1024u};
  /// Bloom filter bits per distinct user key in flushed SSTables (0 disables filter).
  size_t bloom_bits_per_key{10u};
};

/// Per-write durability options passed to `DB::Put()` and `DB::Delete()`.
struct WriteOptions {
  /// Durability mode governing `fsync()` behavior for this write.
  SyncMode sync_mode{SyncMode::kSync};
};

/// Per-read options passed to `DB::Get()` and `DB::NewIterator()`.
struct ReadOptions {
  /// Optional MVCC snapshot sequence number.
  /// When `std::nullopt`, the read observes the latest committed sequence number.
  std::optional<uint64_t> snapshot_seq{std::nullopt};
};

/// Milestone 2 LSM-Tree database backed by WAL, MemTable, and immutable SSTables.
class DB {
 public:
  /// Opens or creates a database at `db_path`, cleaning orphan `*.sst.tmp` files,
  /// loading existing `*.sst` readers (newest-ID-first), and replaying `*.wal`
  /// files (oldest-ID-first) into the active MemTable.
  [[nodiscard]] static Status Open(const Options& options,
                                   const std::filesystem::path& db_path,
                                   std::unique_ptr<DB>* db_out);

  DB(const DB&) = delete;
  DB& operator=(const DB&) = delete;
  DB(DB&&) = delete;
  DB& operator=(DB&&) = delete;
  ~DB();

  /// Durably appends a Put mutation to the WAL and inserts it into the MemTable.
  /// Triggers an automatic SSTable flush if `memtable_size_bytes` is reached.
  [[nodiscard]] Status Put(const WriteOptions& options,
                           std::string_view key,
                           std::string_view value);

  /// Durably appends a Delete tombstone to the WAL and inserts it into the MemTable.
  /// Triggers an automatic SSTable flush if `memtable_size_bytes` is reached.
  [[nodiscard]] Status Delete(const WriteOptions& options,
                              std::string_view key);

  /// Looks up `key` at the snapshot specified in `options`.
  /// Searches the active MemTable, then SSTables from newest to oldest, stopping
  /// immediately on the first visible match (value or tombstone).
  [[nodiscard]] Status Get(const ReadOptions& options,
                           std::string_view key,
                           std::string* value) const;

  /// Explicitly flushes the active MemTable to a new immutable SSTable and rotates
  /// the WAL atomically. No-op returning `Status::Ok()` if no unflushed entries exist.
  [[nodiscard]] Status Flush();

  /// Returns a snapshot-isolated user-facing range iterator over live entries
  /// visible at `options.snapshot_seq` (or `LatestSequence()` when unset).
  [[nodiscard]] std::unique_ptr<Iterator> NewIterator(
      const ReadOptions& options = {}) const;

  /// Returns the latest committed sequence number assigned by this database.
  [[nodiscard]] uint64_t LatestSequence() const noexcept;

 private:
  struct Impl;
  explicit DB(std::unique_ptr<Impl> impl);

  std::unique_ptr<Impl> impl_;
};

}  // namespace lsm

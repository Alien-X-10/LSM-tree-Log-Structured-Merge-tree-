#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "lsm/status.h"
#include "lsm/wal.h"

namespace lsm {

/// Database-wide configuration options passed to `DB::Open()`.
struct Options {
  /// Creates the database directory and WAL if they do not already exist.
  bool create_if_missing{true};
  /// Default durability mode used by the WAL writer.
  SyncMode wal_sync_mode{SyncMode::kSync};
};

/// Per-write durability options passed to `DB::Put()` and `DB::Delete()`.
struct WriteOptions {
  /// Durability mode governing `fsync()` behavior for this write.
  SyncMode sync_mode{SyncMode::kSync};
};

/// Per-read options passed to `DB::Get()`.
struct ReadOptions {
  /// Optional MVCC snapshot sequence number.
  /// When `std::nullopt`, the read observes the latest committed sequence number.
  std::optional<uint64_t> snapshot_seq{std::nullopt};
};

/// Milestone 1 LSM-Tree database interface backed by a WAL and in-memory MemTable.
class DB {
 public:
  /// Opens or creates a database at `db_path`, replaying the WAL to rebuild
  /// the MemTable state before returning.
  [[nodiscard]] static Status Open(const Options& options,
                                   const std::filesystem::path& db_path,
                                   std::unique_ptr<DB>* db_out);

  DB(const DB&) = delete;
  DB& operator=(const DB&) = delete;
  DB(DB&&) = delete;
  DB& operator=(DB&&) = delete;
  ~DB();

  /// Durably appends a Put mutation to the WAL and inserts it into the MemTable.
  [[nodiscard]] Status Put(const WriteOptions& options,
                           std::string_view key,
                           std::string_view value);

  /// Durably appends a Delete tombstone to the WAL and inserts it into the MemTable.
  [[nodiscard]] Status Delete(const WriteOptions& options,
                              std::string_view key);

  /// Looks up `key` at the snapshot specified in `options`.
  /// Returns `Status::Ok()` with `*value` populated if present and not deleted,
  /// or `Status::NotFound()` otherwise.
  [[nodiscard]] Status Get(const ReadOptions& options,
                           std::string_view key,
                           std::string* value) const;

  /// Returns the latest committed sequence number assigned by this database.
  [[nodiscard]] uint64_t LatestSequence() const noexcept;

 private:
  struct Impl;
  explicit DB(std::unique_ptr<Impl> impl);

  std::unique_ptr<Impl> impl_;
};

}  // namespace lsm

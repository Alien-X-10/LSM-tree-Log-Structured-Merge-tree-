#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "lsm/iterator.h"
#include "lsm/status.h"
#include "lsm/wal.h"

namespace lsm {

/// Opaque handle representing a pinned MVCC snapshot sequence number.
/// Must be released via `DB::ReleaseSnapshot()`.
struct Snapshot {
  uint64_t seq{0};
};

/// Per-level storage summary reported by `DB::GetLevelStats()`.
struct LevelStats {
  uint32_t level{0};
  size_t file_count{0};
  uint64_t total_bytes{0};
};

/// Aggregate LSM-tree level and background-work metrics.
struct DBStats {
  std::vector<LevelStats> levels;
  uint64_t flush_count{0};
  uint64_t compaction_count{0};
};

/// Cumulative engine telemetry snapshot used for WA/SA and Bloom I/O metrics.
struct EngineStats {
  std::vector<LevelStats> levels;
  uint64_t flush_count{0};
  uint64_t compaction_count{0};
  uint64_t user_bytes_written{0};
  uint64_t wal_bytes_written{0};
  uint64_t flush_bytes_written{0};
  uint64_t compaction_bytes_read{0};
  uint64_t compaction_bytes_written{0};
  uint64_t bloom_checks{0};
  uint64_t bloom_negatives{0};
  uint64_t data_block_reads{0};
  uint64_t on_disk_sst_bytes{0};
  uint64_t total_dir_bytes{0};
};

/// Database-wide configuration options passed to `DB::Open()`.
struct Options {
  /// Creates the database directory and initial metadata if missing.
  bool create_if_missing{true};
  /// Default durability mode used by the WAL writer.
  SyncMode wal_sync_mode{SyncMode::kSync};
  /// Approximate active MemTable size threshold triggering a background flush.
  size_t memtable_size_bytes{4u * 1024u * 1024u};
  /// Bloom filter bits per distinct user key in flushed/compacted SSTables (0 disables).
  size_t bloom_bits_per_key{10u};
  /// Number of LSM levels (`L0 .. L{num_levels-1}`).
  uint32_t num_levels{4u};
  /// Number of L0 SSTables triggering an `L0 -> L1` compaction.
  size_t l0_compaction_trigger{4u};
  /// Byte budget for level 1 (subsequent levels scale by `level_size_multiplier`).
  uint64_t l1_max_bytes{10u * 1024u * 1024u};
  /// Exponential size multiplier between adjacent sorted levels (`L >= 1`).
  uint64_t level_size_multiplier{10u};
  /// Target maximum byte size per output SSTable written during compaction.
  uint64_t max_sstable_bytes{2u * 1024u * 1024u};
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

/// Milestone 3 LSM-Tree database with MANIFEST/CURRENT recovery, background
/// MemTable flushing, leveled compaction, tombstone GC, and snapshot pinning.
class DB {
 public:
  /// Opens or creates a database at `db_path`, recovering `VersionSet` via
  /// `CURRENT` + `MANIFEST`, garbage-collecting orphan files, and replaying
  /// live WAL files (`id >= log_number`) into the active MemTable.
  [[nodiscard]] static Status Open(const Options& options,
                                   const std::filesystem::path& db_path,
                                   std::unique_ptr<DB>* db_out);

  DB(const DB&) = delete;
  DB& operator=(const DB&) = delete;
  DB(DB&&) = delete;
  DB& operator=(DB&&) = delete;
  ~DB();

  /// Durably appends a Put mutation to the WAL and inserts it into the active MemTable.
  [[nodiscard]] Status Put(const WriteOptions& options,
                           std::string_view key,
                           std::string_view value);

  /// Durably appends a Delete tombstone to the WAL and inserts it into the active MemTable.
  [[nodiscard]] Status Delete(const WriteOptions& options,
                              std::string_view key);

  /// Looks up `key` across active MemTable -> immutable MemTable -> L0 (newest
  /// first) -> L1+ (binary search, <= 1 SSTable per level).
  [[nodiscard]] Status Get(const ReadOptions& options,
                           std::string_view key,
                           std::string* value) const;

  /// Freezes the active MemTable (if non-empty) and waits for background flush
  /// (and any triggered compactions) to complete.
  [[nodiscard]] Status Flush();

  /// Synchronously runs one compaction step for `source_level -> source_level + 1`
  /// if `source_level` is non-empty (regardless of trigger threshold).
  [[nodiscard]] Status CompactLevel(uint32_t source_level);

  /// Flushes any unflushed entries and compacts every level `0 .. num_levels-2`
  /// down to the bottommost level.
  [[nodiscard]] Status CompactAll();

  /// Blocks until all queued background flushes and compactions complete.
  [[nodiscard]] Status WaitForBackgroundWork();

  /// Pins the current latest sequence number so compaction preserves versions
  /// visible to this snapshot until `ReleaseSnapshot()` is called.
  [[nodiscard]] const Snapshot* GetSnapshot();

  /// Releases a snapshot previously returned by `GetSnapshot()`.
  void ReleaseSnapshot(const Snapshot* snapshot);

  /// Returns a snapshot of per-level SSTable counts/bytes and work counters.
  [[nodiscard]] DBStats GetLevelStats() const;

  /// Returns a cumulative telemetry snapshot covering WA, SA, and Bloom/block reads.
  [[nodiscard]] EngineStats GetStats() const;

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

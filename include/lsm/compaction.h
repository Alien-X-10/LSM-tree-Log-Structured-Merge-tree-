#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "lsm/status.h"
#include "lsm/version_edit.h"
#include "lsm/version_set.h"

namespace lsm {

/// Configuration controlling leveled compaction triggers and output sizing.
struct CompactionConfig {
  uint32_t num_levels{4};
  size_t l0_compaction_trigger{4};
  uint64_t l1_max_bytes{10u * 1024u * 1024u};
  uint64_t level_size_multiplier{10u};
  uint64_t max_sstable_bytes{2u * 1024u * 1024u};
  size_t bloom_bits_per_key{10u};
};

/// Describes a single leveled compaction task (`source_level -> target_level`).
struct CompactionJob {
  uint32_t source_level{0};
  uint32_t target_level{1};
  std::vector<std::shared_ptr<FileMetaData>> source_files;
  std::vector<std::shared_ptr<FileMetaData>> target_files;
};

/// Statistics returned by a completed compaction job.
struct CompactionStats {
  uint64_t input_files{0};
  uint64_t output_files{0};
  uint64_t input_entries{0};
  uint64_t output_entries{0};
  uint64_t dropped_overwritten{0};
  uint64_t dropped_tombstones{0};
  uint64_t bytes_read{0};
  uint64_t bytes_written{0};
};

/// Returns the byte budget for sorted level `level >= 1`.
[[nodiscard]] uint64_t MaxBytesForLevel(uint32_t level,
                                        const CompactionConfig& config) noexcept;

/// Selects the highest-priority compaction job according to M3 policy:
///   1. L0 file count >= `l0_compaction_trigger`: all L0 + overlapping L1.
///   2. Highest-scoring sorted level `L` in `[1, num_levels - 2]` with score >= 1.0:
///      one round-robin file from `L` + overlapping files in `L + 1`.
[[nodiscard]] bool PickCompaction(const Version& version,
                                  const CompactionConfig& config,
                                  std::vector<std::string>* level_cursors,
                                  CompactionJob* job_out);

/// Selects a compaction job for `source_level` even if below trigger thresholds
/// (used by explicit full-compaction helpers and targeted tests).
[[nodiscard]] bool PickCompactionForLevel(const Version& version,
                                          uint32_t source_level,
                                          const CompactionConfig& config,
                                          CompactionJob* job_out);

/// Executes k-way merge compaction for `job` against immutable `base_version`,
/// applying snapshot-safe MVCC overwritten-version GC and tombstone GC.
///
/// Output SSTables are written durably (`write-tmp -> fsync -> close -> rename ->
/// fsync(dir)`), opened as `SSTableReader`s, and returned in `*edit_out` (without
/// mutating `VersionSet` or unlinking input files).
[[nodiscard]] Status RunCompaction(
    const std::filesystem::path& db_dir,
    const CompactionConfig& config,
    const Version& base_version,
    const CompactionJob& job,
    uint64_t oldest_snapshot_seq,
    const std::function<uint64_t()>& alloc_file_id,
    VersionEdit* edit_out,
    CompactionStats* stats_out = nullptr);

}  // namespace lsm

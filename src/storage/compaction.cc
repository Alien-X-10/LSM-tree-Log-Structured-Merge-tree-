#include "lsm/compaction.h"

#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "lsm/internal_key.h"
#include "lsm/merging_iterator.h"
#include "lsm/sstable.h"

namespace lsm {
namespace {

void CleanupUncommittedFiles(const std::vector<std::filesystem::path>& paths) {
  std::error_code ec;
  for (const auto& p : paths) {
    std::filesystem::remove(p, ec);
  }
}

CompactionJob BuildL0Compaction(const Version& version) {
  CompactionJob job;
  job.source_level = 0;
  job.target_level = 1;
  job.source_files = version.levels[0];

  std::string min_key = job.source_files[0]->min_user_key;
  std::string max_key = job.source_files[0]->max_user_key;
  for (size_t i = 1; i < job.source_files.size(); ++i) {
    if (job.source_files[i]->min_user_key < min_key) {
      min_key = job.source_files[i]->min_user_key;
    }
    if (job.source_files[i]->max_user_key > max_key) {
      max_key = job.source_files[i]->max_user_key;
    }
  }
  job.target_files = version.GetOverlappingInputs(1, min_key, max_key);
  return job;
}

CompactionJob BuildSortedLevelCompaction(
    const Version& version,
    uint32_t source_level,
    const std::shared_ptr<FileMetaData>& picked) {
  CompactionJob job;
  job.source_level = source_level;
  job.target_level = source_level + 1;
  job.source_files.push_back(picked);
  job.target_files = version.GetOverlappingInputs(
      job.target_level, picked->min_user_key, picked->max_user_key);
  return job;
}

}  // namespace

uint64_t MaxBytesForLevel(uint32_t level,
                          const CompactionConfig& config) noexcept {
  uint64_t budget = config.l1_max_bytes;
  const uint64_t mult = std::max<uint64_t>(config.level_size_multiplier, 1u);
  for (uint32_t i = 1; i < level; ++i) {
    if (budget > std::numeric_limits<uint64_t>::max() / mult) {
      return std::numeric_limits<uint64_t>::max();
    }
    budget *= mult;
  }
  return budget;
}

bool PickCompaction(const Version& version,
                    const CompactionConfig& config,
                    std::vector<std::string>* level_cursors,
                    CompactionJob* job_out) {
  if (job_out == nullptr || version.num_levels() < 2u) {
    return false;
  }
  if (level_cursors != nullptr && level_cursors->size() < version.num_levels()) {
    level_cursors->resize(version.num_levels());
  }

  // Priority 1: L0 trigger.
  if (version.levels[0].size() >= config.l0_compaction_trigger &&
      !version.levels[0].empty()) {
    *job_out = BuildL0Compaction(version);
    return true;
  }

  // Priority 2: highest-scoring sorted level L in [1, num_levels - 2].
  uint32_t best_level = 0;
  double best_score = 0.0;
  for (uint32_t level = 1; level + 1 < version.num_levels(); ++level) {
    if (version.levels[level].empty()) {
      continue;
    }
    const uint64_t budget = MaxBytesForLevel(level, config);
    if (budget == 0) {
      continue;
    }
    const double score =
        static_cast<double>(version.LevelBytes(level)) /
        static_cast<double>(budget);
    if (score >= 1.0 && score > best_score) {
      best_score = score;
      best_level = level;
    }
  }

  if (best_level == 0) {
    return false;
  }

  const auto& files = version.levels[best_level];
  std::shared_ptr<FileMetaData> picked = files[0];
  if (level_cursors != nullptr && !(*level_cursors)[best_level].empty()) {
    const std::string& cursor = (*level_cursors)[best_level];
    for (const auto& f : files) {
      if (f->min_user_key > cursor) {
        picked = f;
        break;
      }
    }
  }
  if (level_cursors != nullptr) {
    (*level_cursors)[best_level] = picked->max_user_key;
  }

  *job_out = BuildSortedLevelCompaction(version, best_level, picked);
  return true;
}

bool PickCompactionForLevel(const Version& version,
                            uint32_t source_level,
                            const CompactionConfig&,
                            CompactionJob* job_out) {
  if (job_out == nullptr || source_level + 1 >= version.num_levels()) {
    return false;
  }
  if (version.levels[source_level].empty()) {
    return false;
  }
  if (source_level == 0) {
    *job_out = BuildL0Compaction(version);
    return true;
  }
  *job_out = BuildSortedLevelCompaction(version, source_level,
                                        version.levels[source_level][0]);
  return true;
}

Status RunCompaction(const std::filesystem::path& db_dir,
                     const CompactionConfig& config,
                     const Version& base_version,
                     const CompactionJob& job,
                     uint64_t oldest_snapshot_seq,
                     const std::function<uint64_t()>& alloc_file_id,
                     VersionEdit* edit_out,
                     CompactionStats* stats_out) {
  if (edit_out == nullptr || !alloc_file_id) {
    return Status::InvalidArgument("RunCompaction invalid output or allocator");
  }
  edit_out->Clear();
  CompactionStats stats;
  stats.input_files = job.source_files.size() + job.target_files.size();

  // Build k-way MergingIterator across all source and target input SSTables.
  std::vector<std::unique_ptr<InternalIterator>> children;
  children.reserve(static_cast<size_t>(stats.input_files));
  for (const auto& f : job.source_files) {
    if (f->reader == nullptr) {
      return Status::Corruption("RunCompaction source SSTable reader is null");
    }
    children.push_back(f->reader->NewIterator());
    stats.bytes_read += f->file_size;
    edit_out->deleted_files.emplace_back(job.source_level, f->file_id);
  }
  for (const auto& f : job.target_files) {
    if (f->reader == nullptr) {
      return Status::Corruption("RunCompaction target SSTable reader is null");
    }
    children.push_back(f->reader->NewIterator());
    stats.bytes_read += f->file_size;
    edit_out->deleted_files.emplace_back(job.target_level, f->file_id);
  }

  auto merge_iter = NewMergingIterator(std::move(children));

  std::vector<std::filesystem::path> created_paths;
  std::unique_ptr<SSTableBuilder> builder;
  uint64_t current_file_id = 0;
  std::filesystem::path current_sst_path;
  uint64_t current_min_seq = std::numeric_limits<uint64_t>::max();
  uint64_t current_max_seq = 0;

  auto finish_current_output = [&]() -> Status {
    if (builder == nullptr) {
      return Status::Ok();
    }
    if (builder->entry_count() == 0) {
      builder->Abandon();
      builder.reset();
      return Status::Ok();
    }

    Status s = builder->Finish();
    if (!s.ok()) {
      builder->Abandon();
      builder.reset();
      return s;
    }
    created_paths.push_back(current_sst_path);

    std::unique_ptr<SSTableReader> raw_reader;
    s = SSTableReader::Open(current_sst_path, &raw_reader);
    if (!s.ok()) {
      builder.reset();
      return s;
    }

    FileMetaData meta;
    meta.file_id = current_file_id;
    meta.level = job.target_level;
    meta.file_size = builder->file_size();
    meta.min_user_key = builder->min_user_key();
    meta.max_user_key = builder->max_user_key();
    meta.min_seq = current_min_seq;
    meta.max_seq = current_max_seq;
    meta.reader = std::shared_ptr<SSTableReader>(std::move(raw_reader));
    edit_out->added_files.push_back(std::move(meta));
    stats.bytes_written += builder->file_size();
    ++stats.output_files;

    builder.reset();
    current_min_seq = std::numeric_limits<uint64_t>::max();
    current_max_seq = 0;
    return Status::Ok();
  };

  auto open_next_output = [&]() -> Status {
    current_file_id = alloc_file_id();
    current_sst_path =
        db_dir / VersionSet::NumberedFileName(current_file_id, ".sst");
    current_min_seq = std::numeric_limits<uint64_t>::max();
    current_max_seq = 0;
    return SSTableBuilder::Open(current_sst_path, config.bloom_bits_per_key,
                                &builder);
  };

  bool has_current_user_key = false;
  std::string current_user_key;
  bool last_seq_le_snapshot = false;

  bool has_emitted_user_key = false;
  std::string last_emitted_user_key;

  for (merge_iter->SeekToFirst(); merge_iter->Valid(); merge_iter->Next()) {
    ++stats.input_entries;

    InternalKey ikey;
    if (!merge_iter->DecodeKey(&ikey)) {
      if (builder != nullptr) {
        builder->Abandon();
      }
      CleanupUncommittedFiles(created_paths);
      return Status::Corruption("RunCompaction encountered corrupt InternalKey");
    }

    bool drop = false;
    if (!has_current_user_key || ikey.user_key != current_user_key) {
      has_current_user_key = true;
      current_user_key.assign(ikey.user_key.data(), ikey.user_key.size());
      last_seq_le_snapshot = false;
    }

    if (last_seq_le_snapshot) {
      // Shadowed by a newer version already visible to oldest_snapshot_seq.
      drop = true;
      ++stats.dropped_overwritten;
    } else if (ikey.seq_no <= oldest_snapshot_seq) {
      last_seq_le_snapshot = true;
      if (ikey.op_type == OpType::kDelete &&
          !base_version.HasOverlapInDeeperLevels(job.target_level,
                                                 ikey.user_key)) {
        // Safe to drop: visible to oldest snapshot and no deeper level overlaps.
        drop = true;
        ++stats.dropped_tombstones;
      }
    }

    if (drop) {
      continue;
    }

    // Split output SSTable ONLY at a user_key boundary so all MVCC versions of
    // a single user_key stay together inside the same SSTable.
    if (builder != nullptr && builder->entry_count() > 0 &&
        has_emitted_user_key && ikey.user_key != last_emitted_user_key &&
        config.max_sstable_bytes > 0 &&
        builder->file_size() >= config.max_sstable_bytes) {
      const Status finish_status = finish_current_output();
      if (!finish_status.ok()) {
        CleanupUncommittedFiles(created_paths);
        return finish_status;
      }
    }

    if (builder == nullptr) {
      const Status open_status = open_next_output();
      if (!open_status.ok()) {
        CleanupUncommittedFiles(created_paths);
        return open_status;
      }
    }

    const Status add_status =
        builder->Add(merge_iter->key(), merge_iter->value());
    if (!add_status.ok()) {
      builder->Abandon();
      CleanupUncommittedFiles(created_paths);
      return add_status;
    }
    current_min_seq = std::min(current_min_seq, ikey.seq_no);
    current_max_seq = std::max(current_max_seq, ikey.seq_no);
    has_emitted_user_key = true;
    last_emitted_user_key.assign(ikey.user_key.data(), ikey.user_key.size());
    ++stats.output_entries;
  }

  if (!merge_iter->status().ok()) {
    const Status iter_status = merge_iter->status();
    if (builder != nullptr) {
      builder->Abandon();
    }
    CleanupUncommittedFiles(created_paths);
    return iter_status;
  }

  const Status final_status = finish_current_output();
  if (!final_status.ok()) {
    CleanupUncommittedFiles(created_paths);
    return final_status;
  }

  if (stats_out != nullptr) {
    *stats_out = stats;
  }
  return Status::Ok();
}

}  // namespace lsm

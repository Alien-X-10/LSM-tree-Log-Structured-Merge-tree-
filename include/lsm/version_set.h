#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "lsm/status.h"
#include "lsm/version_edit.h"

namespace lsm {

/// Immutable snapshot of all live SSTables organized by level.
///
/// Invariants:
/// - `levels[0]`: sorted newest-`file_id`-first (overlapping ranges allowed).
/// - `levels[1 .. N-1]`: sorted strictly ascending by `min_user_key` with
///   non-overlapping key ranges (`file[i].max_user_key < file[i+1].min_user_key`).
struct Version {
  explicit Version(uint32_t num_levels = 4) : levels(num_levels) {}

  std::vector<std::vector<std::shared_ptr<FileMetaData>>> levels;

  [[nodiscard]] uint32_t num_levels() const noexcept {
    return static_cast<uint32_t>(levels.size());
  }

  /// Total on-disk SSTable bytes in `level`.
  [[nodiscard]] uint64_t LevelBytes(uint32_t level) const noexcept;

  /// Binary-searches a sorted level (`level >= 1`) to return the unique SSTable
  /// whose `[min_user_key, max_user_key]` covers `user_key`, or `nullptr`.
  [[nodiscard]] std::shared_ptr<FileMetaData> FindFileInSortedLevel(
      uint32_t level,
      std::string_view user_key) const noexcept;

  /// Returns true iff any level strictly deeper than `target_level` contains a
  /// file whose `[min_user_key, max_user_key]` covers `user_key`.
  [[nodiscard]] bool HasOverlapInDeeperLevels(
      uint32_t target_level,
      std::string_view user_key) const noexcept;

  /// Returns all files in `level` overlapping `[min_key, max_key]` (inclusive).
  [[nodiscard]] std::vector<std::shared_ptr<FileMetaData>> GetOverlappingInputs(
      uint32_t level,
      std::string_view min_key,
      std::string_view max_key) const;

  /// Validates all level ordering and non-overlapping invariants.
  [[nodiscard]] Status ValidateInvariants() const;
};

/// Durable MANIFEST/CURRENT manager tracking immutable `Version` snapshots.
///
/// Callers must externally serialize `LogAndApply()`, `AllocateFileId()`, and
/// state mutations; readers safely hold `std::shared_ptr<const Version>` copies.
class VersionSet {
 public:
  VersionSet(std::filesystem::path db_dir, uint32_t num_levels);
  VersionSet(const VersionSet&) = delete;
  VersionSet& operator=(const VersionSet&) = delete;
  ~VersionSet();

  /// Recovers state from `CURRENT` + `MANIFEST-XXXXXX` (or initializes a fresh
  /// `MANIFEST-000001` + `CURRENT` if no `CURRENT` exists).
  /// On existing DB recovery, rewrites a compacted snapshot manifest and swaps
  /// `CURRENT` atomically.
  [[nodiscard]] Status Recover();

  /// Persists `edit` to the active `MANIFEST` (with `fsync(manifest_fd)`) before
  /// building and installing the new immutable `Version`.
  [[nodiscard]] Status LogAndApply(VersionEdit* edit);

  /// Allocates and returns the next monotonically increasing file ID.
  [[nodiscard]] uint64_t AllocateFileId() noexcept { return next_file_id_++; }

  [[nodiscard]] std::shared_ptr<const Version> current() const noexcept {
    return current_;
  }
  [[nodiscard]] uint64_t next_file_id() const noexcept {
    return next_file_id_;
  }
  [[nodiscard]] uint64_t last_sequence() const noexcept {
    return last_sequence_;
  }
  [[nodiscard]] uint64_t log_number() const noexcept { return log_number_; }
  [[nodiscard]] uint64_t manifest_file_number() const noexcept {
    return manifest_file_number_;
  }
  [[nodiscard]] uint32_t num_levels() const noexcept { return num_levels_; }
  [[nodiscard]] const std::filesystem::path& db_dir() const noexcept {
    return db_dir_;
  }

  /// Returns the set of all SSTable file IDs referenced by `current_`.
  [[nodiscard]] std::set<uint64_t> LiveFileIds() const;

  /// Formats a 6-digit zero-padded manifest filename (`MANIFEST-XXXXXX`).
  [[nodiscard]] static std::string ManifestFileName(uint64_t file_id);

  /// Formats a 6-digit zero-padded table/WAL filename (`XXXXXX.<ext>`).
  [[nodiscard]] static std::string NumberedFileName(uint64_t file_id,
                                                    const char* ext);

  /// Parses `MANIFEST-XXXXXX` returning true and setting `*id_out` on match.
  [[nodiscard]] static bool ParseManifestFileName(const std::string& filename,
                                                  uint64_t* id_out) noexcept;

 private:
  [[nodiscard]] Status WriteSnapshotManifest(uint64_t manifest_id,
                                             const Version& version,
                                             uint64_t next_file_id,
                                             uint64_t last_sequence,
                                             uint64_t log_number,
                                             int* fd_out) const;
  [[nodiscard]] Status SetCurrentFile(uint64_t manifest_id) const;
  [[nodiscard]] Status BuildNextVersion(
      const Version& base,
      const VersionEdit& edit,
      std::shared_ptr<const Version>* out) const;

  std::filesystem::path db_dir_;
  uint32_t num_levels_{4};
  int manifest_fd_{-1};
  uint64_t manifest_file_number_{0};
  uint64_t next_file_id_{1};
  uint64_t last_sequence_{0};
  uint64_t log_number_{0};
  std::shared_ptr<const Version> current_;
};

}  // namespace lsm

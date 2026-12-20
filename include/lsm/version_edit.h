#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "lsm/status.h"

namespace lsm {

class SSTableReader;

/// Metadata describing a single immutable SSTable tracked by `VersionSet`.
struct FileMetaData {
  uint64_t file_id{0};
  uint32_t level{0};
  uint64_t file_size{0};
  std::string min_user_key;
  std::string max_user_key;
  uint64_t min_seq{0};
  uint64_t max_seq{0};
  std::shared_ptr<SSTableReader> reader;
};

/// Delta applied atomically to a `Version` and persisted in `MANIFEST-XXXXXX`.
struct VersionEdit {
  std::optional<uint64_t> next_file_id;
  std::optional<uint64_t> last_sequence;
  std::optional<uint64_t> log_number;
  std::vector<FileMetaData> added_files;
  std::vector<std::pair<uint32_t, uint64_t>> deleted_files;  // (level, file_id)

  void Clear() {
    next_file_id.reset();
    last_sequence.reset();
    log_number.reset();
    added_files.clear();
    deleted_files.clear();
  }

  /// Serializes this edit into tagged little-endian payload bytes.
  [[nodiscard]] std::string EncodeTo() const;

  /// Parses tagged little-endian payload bytes into this edit.
  /// Returns `Status::Corruption` on truncated or malformed records.
  [[nodiscard]] Status DecodeFrom(const char* data, size_t size);
};

}  // namespace lsm

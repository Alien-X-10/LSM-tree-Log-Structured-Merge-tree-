#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>

#include "lsm/block.h"
#include "lsm/bloom_filter.h"
#include "lsm/iterator.h"
#include "lsm/status.h"

namespace lsm {

/// Fixed 48-byte SSTable footer magic (`"LSMTREE1"`).
inline constexpr uint64_t kSSTableMagic = 0x4C534D5452454531ULL;

/// Fixed SSTable footer size in bytes:
/// `[filter_offset:8 | filter_size:8 | index_offset:8 | index_size:8 |
///   magic:8 | footer_crc32c:4 | reserved:4]`.
inline constexpr size_t kSSTableFooterSize = 48;

/// Byte length of an encoded BlockHandle `[offset:8 | size:8]`.
inline constexpr size_t kBlockHandleSize = 16;

/// On-disk byte range covering a checksummed block (body + 4-byte CRC32C).
struct BlockHandle {
  uint64_t offset{0};
  uint64_t size{0};
};

/// Builds an immutable SSTable file atomically:
///   1. Writes `[Data Blocks + CRC32C]`, `[Bloom Filter + CRC32C]`,
///      `[Index Block + CRC32C]`, and the fixed 48-byte Footer to `<path>.tmp`.
///   2. Calls `fsync(tmp_fd)` -> `close(tmp_fd)` -> `rename(tmp, final)` ->
///      `fsync(parent_dir)`.
class SSTableBuilder {
 public:
  /// Opens `<path>.tmp` for building an SSTable that will be atomically
  /// renamed to `path` on `Finish()`.
  [[nodiscard]] static Status Open(
      const std::filesystem::path& path,
      size_t bloom_bits_per_key,
      std::unique_ptr<SSTableBuilder>* out);

  SSTableBuilder(const SSTableBuilder&) = delete;
  SSTableBuilder& operator=(const SSTableBuilder&) = delete;
  SSTableBuilder(SSTableBuilder&&) = delete;
  SSTableBuilder& operator=(SSTableBuilder&&) = delete;
  ~SSTableBuilder();

  /// Appends `(encoded_internal_key, value)` in strictly increasing canonical
  /// `InternalKey` order.
  [[nodiscard]] Status Add(std::string_view encoded_internal_key,
                           std::string_view value);

  /// Flushes pending blocks, writes Filter/Index/Footer, syncs, and atomically
  /// renames `<path>.tmp` to `path`.
  [[nodiscard]] Status Finish();

  /// Closes and removes `<path>.tmp` without publishing `path`.
  void Abandon();

  [[nodiscard]] const std::string& min_user_key() const noexcept {
    return min_user_key_;
  }
  [[nodiscard]] const std::string& max_user_key() const noexcept {
    return max_user_key_;
  }
  [[nodiscard]] uint64_t max_seq_no() const noexcept { return max_seq_no_; }
  [[nodiscard]] uint64_t entry_count() const noexcept { return entry_count_; }
  [[nodiscard]] uint64_t file_size() const noexcept { return offset_; }
  [[nodiscard]] const std::filesystem::path& path() const noexcept {
    return final_path_;
  }

 private:
  SSTableBuilder(std::filesystem::path final_path,
                 std::filesystem::path tmp_path,
                 int fd,
                 size_t bloom_bits_per_key);

  [[nodiscard]] Status FlushDataBlock();
  [[nodiscard]] Status WriteBlock(std::string_view body,
                                  BlockHandle* handle_out);

  std::filesystem::path final_path_;
  std::filesystem::path tmp_path_;
  int fd_{-1};
  uint64_t offset_{0};
  bool finished_{false};
  bool abandoned_{false};

  BlockBuilder data_block_;
  BlockBuilder index_block_;
  BloomFilterBuilder filter_builder_;

  std::string min_user_key_;
  std::string max_user_key_;
  std::string last_key_;
  std::string last_user_key_;
  bool has_last_user_key_{false};
  uint64_t max_seq_no_{0};
  uint64_t entry_count_{0};
};

/// Shared cumulative I/O counter sink aggregated across live and retired
/// `SSTableReader` instances so engine telemetry remains strictly monotonic
/// across background compactions and concurrent snapshot reads.
struct SSTableIOStats {
  std::atomic<uint64_t> bloom_checks{0};
  std::atomic<uint64_t> bloom_negatives{0};
  std::atomic<uint64_t> data_block_reads{0};
};

/// Immutable, thread-safe SSTable reader backed by POSIX `pread()`.
///
/// Multiple reader threads may call `Get()` and `NewIterator()` concurrently
/// on the same `SSTableReader` instance with zero external locking.
class SSTableReader {
 public:
  /// Opens `path` read-only, validates the 48-byte footer magic/CRC32C, and
  /// loads & verifies the Bloom filter and Index blocks into memory.
  [[nodiscard]] static Status Open(const std::filesystem::path& path,
                                   std::unique_ptr<SSTableReader>* out);

  SSTableReader(const SSTableReader&) = delete;
  SSTableReader& operator=(const SSTableReader&) = delete;
  SSTableReader(SSTableReader&&) = delete;
  SSTableReader& operator=(SSTableReader&&) = delete;
  ~SSTableReader();

  /// Point lookup for `user_key` at MVCC snapshot `read_seq`.
  /// Checks the Bloom filter on `user_key` first to skip disk I/O when absent.
  /// Returns `Status::Ok()` with `*value` populated on `kPut`,
  /// `Status::NotFound()` on `kDelete` tombstone or missing key, or
  /// `Status::Corruption`/`IOError` on disk/checksum failure.
  /// Sets `*is_tombstone = true` (when non-null) if a `kDelete` tombstone was
  /// found so callers stop searching older SSTables.
  [[nodiscard]] Status Get(std::string_view user_key,
                           uint64_t read_seq,
                           std::string* value,
                           bool* is_tombstone = nullptr) const;

  /// Returns a lazy two-level `InternalIterator` reading data blocks via `pread()`.
  /// Caller must keep this `SSTableReader` alive while using the iterator.
  [[nodiscard]] std::unique_ptr<InternalIterator> NewIterator() const;

  /// Reads and CRC32C-verifies the Data Block referenced by `handle`.
  [[nodiscard]] Status ReadDataBlock(const BlockHandle& handle,
                                     std::unique_ptr<BlockReader>* out) const;

  /// Resets atomic ablation metrics counters to zero.
  void ResetStats() noexcept;

  /// Attaches an optional shared cumulative stats sink. Must be called before
  /// publishing this reader to concurrent threads.
  void AttachStatsSink(std::shared_ptr<SSTableIOStats> sink) noexcept;

  [[nodiscard]] uint64_t bloom_checks() const noexcept {
    return bloom_checks_.load(std::memory_order_relaxed);
  }
  [[nodiscard]] uint64_t bloom_negatives() const noexcept {
    return bloom_negatives_.load(std::memory_order_relaxed);
  }
  [[nodiscard]] uint64_t data_block_reads() const noexcept {
    return data_block_reads_.load(std::memory_order_relaxed);
  }

  [[nodiscard]] uint64_t file_size() const noexcept { return file_size_; }
  [[nodiscard]] const std::filesystem::path& path() const noexcept {
    return path_;
  }
  [[nodiscard]] size_t num_data_blocks() const noexcept {
    return index_block_->num_entries();
  }
  [[nodiscard]] bool bloom_enabled() const noexcept {
    return bloom_filter_.enabled();
  }

 private:
  SSTableReader(std::filesystem::path path,
                int fd,
                uint64_t file_size,
                uint64_t data_section_end,
                BloomFilterReader bloom_filter,
                std::unique_ptr<BlockReader> index_block);

  std::filesystem::path path_;
  int fd_{-1};
  uint64_t file_size_{0};
  uint64_t data_section_end_{0};
  BloomFilterReader bloom_filter_;
  std::unique_ptr<BlockReader> index_block_;

  mutable std::atomic<uint64_t> bloom_checks_{0};
  mutable std::atomic<uint64_t> bloom_negatives_{0};
  mutable std::atomic<uint64_t> data_block_reads_{0};
  std::shared_ptr<SSTableIOStats> stats_sink_;
};

}  // namespace lsm

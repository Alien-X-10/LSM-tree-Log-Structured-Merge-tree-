#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "lsm/iterator.h"
#include "lsm/status.h"

namespace lsm {

/// Target uncompressed data/index block size (4 KiB).
inline constexpr size_t kDefaultBlockSize = 4096;

/// Size of the trailing CRC32C checksum written after each block body on disk.
inline constexpr size_t kBlockChecksumSize = 4;

/// Key comparison mode used by `BlockReader::NewIterator()`.
enum class BlockKeyOrder : uint8_t {
  /// Canonical InternalKey ordering (`user_key ASC, seq_no DESC, op_type DESC`).
  kInternalKey = 0,
  /// Raw lexicographical unsigned byte ordering (for unit tests or plain keys).
  kBytewise = 1,
};

/// Builds a checksummed SSTable data or index block.
///
/// Body wire layout (explicit little-endian):
///   `[entry_0] ... [entry_{N-1}] [offset_0:4 | ... | offset_{N-1}:4 | num_entries:4]`
/// where each entry is `[key_len:4 | val_len:4 | key_bytes | val_bytes]`.
/// When written to disk, a 4-byte `crc32c` trailer covering the body is appended.
class BlockBuilder {
 public:
  BlockBuilder() = default;

  /// Appends a `(key, value)` entry to the block.
  /// Precondition: `Finish()` has not been called since the last `Reset()`.
  void Add(std::string_view key, std::string_view value);

  /// Finalizes the block body (appending the offset table and `num_entries:4`)
  /// and returns a view of the completed body bytes.
  [[nodiscard]] std::string_view Finish();

  /// Resets the builder so it can construct the next block.
  void Reset();

  /// Returns an estimate of the finalized block body size in bytes (excluding CRC).
  [[nodiscard]] size_t CurrentSizeEstimate() const noexcept;

  /// Returns true if no entries have been added since construction or `Reset()`.
  [[nodiscard]] bool Empty() const noexcept { return offsets_.empty(); }

 private:
  std::string buffer_;
  std::vector<uint32_t> offsets_;
  bool finished_{false};
};

/// Appends the 4-byte little-endian CRC32C checksum trailer covering `body`.
[[nodiscard]] std::string AppendBlockChecksum(std::string_view body);

/// Validates the trailing 4-byte CRC32C checksum on `raw_with_crc` and sets
/// `*body_out` to the verified payload (excluding the 4-byte trailer).
[[nodiscard]] Status VerifyAndStripBlockChecksum(std::string_view raw_with_crc,
                                                 std::string_view* body_out);

/// Immutable, checksum-validated reader supporting O(log N) binary-search seeks
/// over a 4 KB Data or Index block. Thread-safe for concurrent readers.
class BlockReader {
 public:
  /// Validates `raw_with_crc` (CRC32C + full offset/length bounds validation)
  /// and constructs an immutable `BlockReader`.
  [[nodiscard]] static Status Open(std::string raw_with_crc,
                                   std::unique_ptr<BlockReader>* out);

  /// Returns the number of entries in this block.
  [[nodiscard]] size_t num_entries() const noexcept { return offsets_.size(); }

  /// Returns the decoded `(key, value)` of entry `index`.
  /// Precondition: `index < num_entries()`.
  void EntryAt(size_t index,
               std::string_view* key_out,
               std::string_view* value_out) const noexcept;

  /// Returns an iterator over this block ordered by `key_order`.
  /// Caller must keep this `BlockReader` alive while using the iterator.
  [[nodiscard]] std::unique_ptr<InternalIterator> NewIterator(
      BlockKeyOrder key_order = BlockKeyOrder::kInternalKey) const;

 private:
  BlockReader(std::string body, std::vector<uint32_t> offsets);

  std::string body_;
  std::vector<uint32_t> offsets_;
};

}  // namespace lsm

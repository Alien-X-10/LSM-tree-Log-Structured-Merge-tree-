#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>

#include "lsm/status.h"

namespace lsm {

/// Fixed header size (bytes) of a self-framed WAL record:
/// [crc32c:4 | payload_len:4 | op_type:1 | seq_no:8 | key_len:4 | val_len:4].
inline constexpr size_t kWalHeaderSize = 25;

/// Byte offset where the CRC32C-covered region begins: bytes [4 .. end),
/// covering [payload_len | op_type | seq_no | key_len | val_len | key | value].
inline constexpr size_t kWalChecksumOffset = 4;

/// Fixed payload size (bytes) counted inside `payload_len`:
/// [op_type:1 | seq_no:8 | key_len:4 | val_len:4].
inline constexpr uint32_t kWalPayloadFixedSize = 17;

/// Maximum permitted total size of a single WAL record (64 MiB).
inline constexpr size_t kWalMaxRecordSize = 64u * 1024u * 1024u;

/// Logical mutation type stored in WAL records and MemTable entries.
enum class OpType : uint8_t {
  kPut = 1,
  kDelete = 2,
};

/// Durability policy controlling when WAL appends invoke `fsync()`.
enum class SyncMode : uint8_t {
  /// Write to the OS page cache without calling `fsync()` per append.
  kNone = 0,
  /// Call `fsync()` on the WAL file descriptor before returning from every append.
  kSync = 1,
  /// Batch concurrent writers so a single `fsync()` covers multiple appended records.
  kGroupCommit = 2,
};

/// Decoded in-memory representation of a single WAL record.
struct WalRecord {
  OpType op_type{OpType::kPut};
  uint64_t seq_no{0};
  std::string key;
  std::string value;
};

/// Append-only Write-Ahead Log writer enforcing POSIX durability semantics.
///
/// Record wire layout (little-endian integers):
/// `[crc32c:4 | payload_len:4 | op_type:1 | seq_no:8 | key_len:4 | val_len:4 | key | value]`
/// where `crc32c` covers bytes `[4 .. end)`.
class WALWriter {
 public:
  /// Opens or creates a WAL file at `path` with the specified `sync_mode`.
  /// When creating a new file, the parent directory fd is synced durably.
  [[nodiscard]] static Status Open(const std::filesystem::path& path,
                                   SyncMode sync_mode,
                                   std::unique_ptr<WALWriter>* out);

  WALWriter(const WALWriter&) = delete;
  WALWriter& operator=(const WALWriter&) = delete;
  WALWriter(WALWriter&&) = delete;
  WALWriter& operator=(WALWriter&&) = delete;
  ~WALWriter();

  /// Encodes and appends `record` to the log, honoring the configured `SyncMode`.
  /// Rejects records exceeding `kWalMaxRecordSize` with `Status::InvalidArgument`.
  [[nodiscard]] Status Append(const WalRecord& record);

  /// Forces buffered data to stable storage via `fsync()`.
  [[nodiscard]] Status Sync();

  /// Flushes pending state and closes the underlying file descriptor.
  [[nodiscard]] Status Close();

  /// Returns the current logical size of the WAL file in bytes.
  [[nodiscard]] uint64_t FileSize() const noexcept;

  /// Returns the filesystem path of the WAL file.
  [[nodiscard]] const std::filesystem::path& path() const noexcept;

 private:
  struct Impl;
  explicit WALWriter(std::unique_ptr<Impl> impl);

  std::unique_ptr<Impl> impl_;
};

/// Sequential Write-Ahead Log reader supporting integrity checks and crash recovery.
///
/// Recovery semantics:
/// - Torn tail (incomplete or corrupted trailing record): truncate back to the last
///   valid record offset via `ftruncate()` followed by `fsync()`.
/// - Mid-file corruption (CRC mismatch, invalid lengths, or record > 64 MiB before
///   the tail): return `Status::Corruption`.
class WALReader {
 public:
  /// Callback invoked for each validated record during replay.
  using RecordCallback = std::function<Status(const WalRecord& record)>;

  /// Opens an existing WAL file at `path` for sequential reading and recovery.
  [[nodiscard]] static Status Open(const std::filesystem::path& path,
                                   std::unique_ptr<WALReader>* out);

  WALReader(const WALReader&) = delete;
  WALReader& operator=(const WALReader&) = delete;
  WALReader(WALReader&&) = delete;
  WALReader& operator=(WALReader&&) = delete;
  ~WALReader();

  /// Reads and validates the next record into `*record`.
  /// Sets `*eof = true` and returns `Status::Ok()` when cleanly reaching EOF.
  [[nodiscard]] Status ReadNext(WalRecord* record, bool* eof);

  /// Replays all valid records from the current offset, invoking `callback` for each.
  /// If a torn tail is encountered, truncates the file back to `LastValidOffset()`
  /// with `ftruncate()` + `fsync()`, optionally writing the truncated byte count to
  /// `*truncated_bytes`. Returns `Status::Corruption` on mid-file corruption.
  [[nodiscard]] Status Replay(const RecordCallback& callback,
                              uint64_t* truncated_bytes = nullptr);

  /// Truncates the WAL file back to `LastValidOffset()` and calls `fsync()`.
  [[nodiscard]] Status TruncateToValidOffset();

  /// Returns the byte offset immediately following the last validated record.
  [[nodiscard]] uint64_t LastValidOffset() const noexcept;

  /// Returns the filesystem path of the WAL file.
  [[nodiscard]] const std::filesystem::path& path() const noexcept;

 private:
  struct Impl;
  explicit WALReader(std::unique_ptr<Impl> impl);

  std::unique_ptr<Impl> impl_;
};

}  // namespace lsm

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "lsm/status.h"

namespace lsm {

/// Builds a custom Kirsch-Mitzenmacher double-hashing Bloom filter over user keys.
///
/// Serialized wire format: `[num_hashes:1 | bitset_bytes...]`.
/// When `bits_per_key == 0`, builds a disabled filter (`num_hashes == 0`) whose
/// reader always returns `true`.
class BloomFilterBuilder {
 public:
  /// Default bits allocated per inserted user key (~1% false positive rate).
  static constexpr size_t kDefaultBitsPerKey = 10;

  explicit BloomFilterBuilder(size_t bits_per_key = kDefaultBitsPerKey);

  /// Records a **user key only** (never seq_no or op_type) for filter insertion.
  void AddUserKey(std::string_view user_key);

  /// Finalizes and returns the serialized filter bytes `[num_hashes:1 | bitset...]`.
  [[nodiscard]] std::string Finish() const;

  /// Clears all recorded keys so the builder can be reused.
  void Reset();

  /// Returns true when filtering is enabled (`bits_per_key > 0`).
  [[nodiscard]] bool enabled() const noexcept { return bits_per_key_ > 0; }

  /// Returns the number of user keys added so far.
  [[nodiscard]] size_t num_keys() const noexcept { return key_hashes_.size(); }

 private:
  size_t bits_per_key_{kDefaultBitsPerKey};
  std::vector<uint64_t> key_hashes_;
};

/// Immutable reader over a serialized Bloom filter block (without trailing CRC).
/// Thread-safe for concurrent `MayContain()` calls from multiple readers.
class BloomFilterReader {
 public:
  /// Parses and validates serialized filter bytes `[num_hashes:1 | bitset...]`.
  [[nodiscard]] static Status Open(std::string_view serialized,
                                   BloomFilterReader* out);

  /// Returns false iff `user_key` is definitely absent from the indexed SSTable.
  /// Always returns true when the filter is disabled (`num_hashes == 0`).
  [[nodiscard]] bool MayContain(std::string_view user_key) const noexcept;

  /// Returns true iff filtering is enabled (`num_hashes > 0`).
  [[nodiscard]] bool enabled() const noexcept { return num_hashes_ > 0; }

  /// Returns the configured hash probe count `k` (`0` when disabled).
  [[nodiscard]] uint8_t num_hashes() const noexcept { return num_hashes_; }

  /// Returns the underlying bitset size in bytes.
  [[nodiscard]] size_t bitset_bytes() const noexcept { return bitset_.size(); }

 private:
  uint8_t num_hashes_{0};
  std::vector<uint8_t> bitset_;
};

}  // namespace lsm

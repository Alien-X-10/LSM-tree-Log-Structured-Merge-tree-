#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace lsm {

/// Encodes a 32-bit unsigned integer into `dst` in explicit little-endian order.
/// Caller must ensure `dst` points to at least 4 writable bytes.
void EncodeFixed32(char* dst, uint32_t value) noexcept;

/// Encodes a 64-bit unsigned integer into `dst` in explicit little-endian order.
/// Caller must ensure `dst` points to at least 8 writable bytes.
void EncodeFixed64(char* dst, uint64_t value) noexcept;

/// Appends `value` to `*dst` encoded in explicit little-endian order (4 bytes).
void PutFixed32(std::string* dst, uint32_t value);

/// Appends `value` to `*dst` encoded in explicit little-endian order (8 bytes).
void PutFixed64(std::string* dst, uint64_t value);

/// Decodes a 32-bit unsigned integer from `ptr` assuming little-endian order.
/// Caller must ensure `ptr` points to at least 4 readable bytes.
[[nodiscard]] uint32_t DecodeFixed32(const char* ptr) noexcept;

/// Decodes a 64-bit unsigned integer from `ptr` assuming little-endian order.
/// Caller must ensure `ptr` points to at least 8 readable bytes.
[[nodiscard]] uint64_t DecodeFixed64(const char* ptr) noexcept;

/// Extends an existing CRC32C checksum (Castagnoli polynomial 0x82F63B78,
/// init 0xFFFFFFFF, xorout 0xFFFFFFFF) over `[data, data + length)`.
/// Pure C++20 implementation with no hardware-only requirement.
[[nodiscard]] uint32_t Crc32cExtend(uint32_t init_crc,
                                    const char* data,
                                    size_t length) noexcept;

/// Computes the CRC32C checksum (Castagnoli polynomial 0x82F63B78) over
/// `[data, data + length)`.
/// Standard test vector: Crc32c("123456789", 9) == 0xE3069283.
[[nodiscard]] uint32_t Crc32c(const char* data, size_t length) noexcept;

/// Computes the CRC32C checksum over the bytes in `data`.
/// Standard test vector: Crc32c("123456789") == 0xE3069283.
[[nodiscard]] uint32_t Crc32c(std::string_view data) noexcept;

}  // namespace lsm

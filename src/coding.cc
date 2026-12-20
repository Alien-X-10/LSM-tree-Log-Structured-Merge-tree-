#include "lsm/coding.h"

namespace lsm {

void EncodeFixed32(char* /*dst*/, uint32_t /*value*/) noexcept {
  // TODO(M1): Implement explicit little-endian encoding.
}

void EncodeFixed64(char* /*dst*/, uint64_t /*value*/) noexcept {
  // TODO(M1): Implement explicit little-endian encoding.
}

void PutFixed32(std::string* /*dst*/, uint32_t /*value*/) {
  // TODO(M1): Implement explicit little-endian append.
}

void PutFixed64(std::string* /*dst*/, uint64_t /*value*/) {
  // TODO(M1): Implement explicit little-endian append.
}

uint32_t DecodeFixed32(const char* /*ptr*/) noexcept {
  // TODO(M1): Implement explicit little-endian decoding.
  return 0;
}

uint64_t DecodeFixed64(const char* /*ptr*/) noexcept {
  // TODO(M1): Implement explicit little-endian decoding.
  return 0;
}

uint32_t Crc32cExtend(uint32_t /*init_crc*/,
                      const char* /*data*/,
                      size_t /*length*/) noexcept {
  // TODO(M1): Implement pure C++20 Castagnoli CRC32C (0x82F63B78).
  return 0;
}

uint32_t Crc32c(const char* /*data*/, size_t /*length*/) noexcept {
  // TODO(M1): Implement pure C++20 Castagnoli CRC32C (0x82F63B78).
  return 0;
}

uint32_t Crc32c(std::string_view /*data*/) noexcept {
  // TODO(M1): Implement pure C++20 Castagnoli CRC32C (0x82F63B78).
  return 0;
}

}  // namespace lsm

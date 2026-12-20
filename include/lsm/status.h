#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace lsm {

/// Status codes returned explicitly by storage engine operations.
/// Exceptions are not used for control flow.
enum class StatusCode : uint8_t {
  kOk = 0,
  kNotFound = 1,
  kCorruption = 2,
  kIOError = 3,
  kInvalidArgument = 4,
};

/// Lightweight result value representing success or a categorized failure.
class Status {
 public:
  /// Constructs an OK status.
  Status() noexcept;

  Status(const Status&) = default;
  Status& operator=(const Status&) = default;
  Status(Status&&) noexcept = default;
  Status& operator=(Status&&) noexcept = default;
  ~Status() = default;

  /// Returns a status representing success.
  [[nodiscard]] static Status Ok() noexcept;

  /// Returns a status indicating that the requested key or entry was not found.
  [[nodiscard]] static Status NotFound(std::string_view message = {});

  /// Returns a status indicating corrupted on-disk or framed data.
  [[nodiscard]] static Status Corruption(std::string_view message = {});

  /// Returns a status indicating a filesystem or POSIX I/O failure.
  [[nodiscard]] static Status IOError(std::string_view message = {});

  /// Returns a status indicating an invalid argument or violated precondition.
  [[nodiscard]] static Status InvalidArgument(std::string_view message = {});

  /// Returns true if the status indicates success.
  [[nodiscard]] bool ok() const noexcept;

  /// Returns true if the status represents a NotFound result.
  [[nodiscard]] bool IsNotFound() const noexcept;

  /// Returns true if the status represents data corruption.
  [[nodiscard]] bool IsCorruption() const noexcept;

  /// Returns true if the status represents an I/O error.
  [[nodiscard]] bool IsIOError() const noexcept;

  /// Returns true if the status represents an invalid argument.
  [[nodiscard]] bool IsInvalidArgument() const noexcept;

  /// Returns the underlying status code.
  [[nodiscard]] StatusCode code() const noexcept;

  /// Returns the diagnostic message associated with a non-OK status.
  [[nodiscard]] const std::string& message() const noexcept;

  /// Returns a human-readable string representation (e.g. "OK" or "NotFound: ...").
  [[nodiscard]] std::string ToString() const;

 private:
  Status(StatusCode code, std::string_view message);

  StatusCode code_{StatusCode::kOk};
  std::string message_;
};

}  // namespace lsm

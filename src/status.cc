#include "lsm/status.h"

namespace lsm {

Status::Status() noexcept = default;

Status::Status(StatusCode code, std::string_view message)
    : code_(code), message_(message) {}

Status Status::Ok() noexcept {
  return Status();
}

Status Status::NotFound(std::string_view message) {
  return Status(StatusCode::kNotFound, message);
}

Status Status::Corruption(std::string_view message) {
  return Status(StatusCode::kCorruption, message);
}

Status Status::IOError(std::string_view message) {
  return Status(StatusCode::kIOError, message);
}

Status Status::InvalidArgument(std::string_view message) {
  return Status(StatusCode::kInvalidArgument, message);
}

bool Status::ok() const noexcept {
  return code_ == StatusCode::kOk;
}

bool Status::IsNotFound() const noexcept {
  return code_ == StatusCode::kNotFound;
}

bool Status::IsCorruption() const noexcept {
  return code_ == StatusCode::kCorruption;
}

bool Status::IsIOError() const noexcept {
  return code_ == StatusCode::kIOError;
}

bool Status::IsInvalidArgument() const noexcept {
  return code_ == StatusCode::kInvalidArgument;
}

StatusCode Status::code() const noexcept {
  return code_;
}

const std::string& Status::message() const noexcept {
  return message_;
}

std::string Status::ToString() const {
  const char* label = "Unknown";
  switch (code_) {
    case StatusCode::kOk:
      return "OK";
    case StatusCode::kNotFound:
      label = "NotFound";
      break;
    case StatusCode::kCorruption:
      label = "Corruption";
      break;
    case StatusCode::kIOError:
      label = "IOError";
      break;
    case StatusCode::kInvalidArgument:
      label = "InvalidArgument";
      break;
  }

  std::string result(label);
  if (!message_.empty()) {
    result.append(": ");
    result.append(message_);
  }
  return result;
}

}  // namespace lsm

#pragma once

#include <string_view>

#include "lsm/internal_key.h"
#include "lsm/status.h"

namespace lsm {

/// Forward-only internal iterator yielding canonical encoded InternalKeys
/// (`[user_key | packed_tag:8 (LE)]`) in ascending canonical order.
class InternalIterator {
 public:
  InternalIterator() = default;
  InternalIterator(const InternalIterator&) = delete;
  InternalIterator& operator=(const InternalIterator&) = delete;
  virtual ~InternalIterator() = default;

  /// Returns true iff the iterator is positioned at a valid entry.
  [[nodiscard]] virtual bool Valid() const = 0;

  /// Positions the iterator at the first entry (if any).
  virtual void SeekToFirst() = 0;

  /// Positions the iterator at the first entry >= `target_internal_key`.
  virtual void Seek(std::string_view target_internal_key) = 0;

  /// Advances the iterator to the next entry.
  /// Precondition: `Valid()` is true.
  virtual void Next() = 0;

  /// Returns the canonical encoded InternalKey at the current position.
  /// Precondition: `Valid()` is true.
  [[nodiscard]] virtual std::string_view key() const = 0;

  /// Returns the value bytes at the current position.
  /// Precondition: `Valid()` is true.
  [[nodiscard]] virtual std::string_view value() const = 0;

  /// Returns `Status::Ok()` unless an I/O or corruption error occurred.
  [[nodiscard]] virtual Status status() const = 0;

  /// Convenience helper decoding the current encoded InternalKey into `*out`.
  [[nodiscard]] bool DecodeKey(InternalKey* out) const noexcept {
    return Valid() && DecodeInternalKey(key(), out);
  }
};

/// User-facing forward-only iterator yielding live MVCC-filtered user keys.
class Iterator {
 public:
  Iterator() = default;
  Iterator(const Iterator&) = delete;
  Iterator& operator=(const Iterator&) = delete;
  virtual ~Iterator() = default;

  /// Returns true iff the iterator is positioned at a valid live entry.
  [[nodiscard]] virtual bool Valid() const = 0;

  /// Positions the iterator at the first live user key (if any).
  virtual void SeekToFirst() = 0;

  /// Positions the iterator at the first live user key >= `user_key`.
  virtual void Seek(std::string_view user_key) = 0;

  /// Advances the iterator to the next live user key.
  /// Precondition: `Valid()` is true.
  virtual void Next() = 0;

  /// Returns the user key at the current position.
  /// Precondition: `Valid()` is true.
  [[nodiscard]] virtual std::string_view key() const = 0;

  /// Returns the value bytes at the current position.
  /// Precondition: `Valid()` is true.
  [[nodiscard]] virtual std::string_view value() const = 0;

  /// Returns `Status::Ok()` unless an I/O or corruption error occurred.
  [[nodiscard]] virtual Status status() const = 0;
};

}  // namespace lsm

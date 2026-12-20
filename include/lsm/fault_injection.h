#pragma once

#include <string_view>

#include "lsm/status.h"

namespace lsm {

/// Deterministic white-box fault-injection boundaries used by crash recovery
/// tests to simulate an abrupt stop at exact atomic-protocol transitions.
enum class FaultPoint {
  /// After writing and fsyncing `<path>.sst.tmp` (and closing its fd),
  /// immediately before `rename(tmp, final)`.
  kAfterSstTmpWrite = 1,
  /// After `rename(tmp, final)` and `fsync(parent_dir)`, immediately before
  /// the new SSTable is committed in `MANIFEST`.
  kAfterSstRename = 2,
  /// After writing, fsyncing, renaming, and dir-syncing a snapshot `MANIFEST`,
  /// immediately before atomically swapping `CURRENT`.
  kAfterManifestSync = 3,
  /// After a flush commits the new SSTable and `log_number` to `MANIFEST` and
  /// installs the new `Version` in memory, immediately before unlinking the
  /// obsolete WAL file.
  kAfterFlushManifestCommit = 4,
};

/// Callback invoked when execution reaches a `FaultPoint`.
/// Return `true` to inject a fault (`Status::IOError`) and abort the current
/// operation at that exact boundary; return `false` to proceed normally.
using FaultInjectionCallback = bool (*)(FaultPoint point,
                                        std::string_view context);

/// Registers or clears (`nullptr`) the process-wide fault-injection callback.
/// Disabled (`nullptr`) by default. Safe to update across threads via atomics.
void SetFaultInjectionCallback(FaultInjectionCallback callback) noexcept;

/// Returns the currently registered fault-injection callback (or `nullptr`).
[[nodiscard]] FaultInjectionCallback GetFaultInjectionCallback() noexcept;

/// Returns a stable human-readable name for `point`.
[[nodiscard]] const char* FaultPointName(FaultPoint point) noexcept;

/// Fast-path inline check invoked at each atomic boundary.
/// Performs a single relaxed atomic load when disabled (zero allocations/locks).
[[nodiscard]] Status MaybeInjectFault(FaultPoint point,
                                      std::string_view context);

}  // namespace lsm

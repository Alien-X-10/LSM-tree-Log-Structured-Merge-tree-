# Milestone 4 Specification (`docs/M4_SPEC.md`)

> Scope: Recovery edge-case audit, deterministic atomic-boundary fault-injection tests, and a real multi-process `fork()` + `execv()` + `SIGKILL` crash-injection harness with a linearizable `INTENT`/`ACK` crash oracle.
> All code follows `.agent/rules/lsm-engine.md` (C++20, `-Wall -Wextra -Wpedantic -Werror`, explicit little-endian encoding, strict POSIX `fsync(file) -> rename -> fsync(dir)` durability, explicit `Status` returns).

---

## 1. Phase 1 Recovery Edge-Case Audit Summary

Audited `src/db.cc`, `src/storage/version_set.cc`, `src/sstable/sstable.cc`, `src/storage/compaction.cc`, and `src/wal/wal.cc` against five crash windows:

1. **Leftover `*.tmp` files (`CURRENT.tmp`, `MANIFEST-*.tmp`, `*.sst.tmp`)**
   - `DB::Open()` removes every entry ending in `.tmp` and calls `FsyncDir(clean_dir)`.
   - **Fix applied:** `VersionSet::WriteSnapshotManifest()` previously wrote directly to `MANIFEST-XXXXXX` instead of `MANIFEST-XXXXXX.tmp`. It now writes to `MANIFEST-XXXXXX.tmp` → `fsync(fd)` → `rename(tmp, final)` → `fsync(dir)` (keeping `fd` open across the POSIX rename so subsequent `LogAndApply()` appends hit the exact inode), guaranteeing a partial snapshot manifest never appears under a final `MANIFEST-*` filename.
2. **Orphan `*.sst` renamed before `MANIFEST` fsync**
   - `DB::Open()` compares every numbered `*.sst` against `versions->LiveFileIds()` and unlinks unreferenced files before calling `FsyncDir(clean_dir)`.
3. **Unreferenced `MANIFEST-*` written before `CURRENT` swap**
   - `DB::Open()` unlinks every `MANIFEST-*` whose ID differs from `versions->manifest_file_number()` and calls `FsyncDir(clean_dir)`.
4. **Live WAL file-ID collision after crash during concurrent compaction + WAL rotation**
   - **Bug found & fixed:** `VersionSet::Recover()` previously computed `max_seen_id` from `old_manifest_id`, `recovered_log_number`, and live SSTable IDs, omitting surviving `*.wal` files (`id >= recovered_log_number`). If background compaction allocated SSTable IDs before `FreezeMemTableLocked()` allocated a higher `new_wal_id` and `SIGKILL` fired before either edit committed to `MANIFEST`, recovery reset `next_file_id_` below `active_wal_id`. A later `FreezeMemTableLocked()` could then allocate `new_wal_id == active_wal_id`, causing `imm_wal_path == current_wal_path` and letting `ExecuteFlush()` unlink the active WAL containing acknowledged writes.
   - `VersionSet::Recover()` now scans `db_dir_` for `*.wal` files with `id >= recovered_log_number` and folds them into `max_seen_id` (with overflow guard) so `final_next_id > new_manifest_id > active_wal_id` strictly.
5. **Duplicate/idempotent WAL replay (`seq_no` ordering)**
   - After a flush commits `MANIFEST` with `log_number = new_wal_id`, `DB::Open()` deletes `old_wal` (`id < log_number`).
   - **Hardening fix applied:** `DB::Open()` now also skips any replayed WAL record with `record.seq_no <= versions->last_sequence()`, guaranteeing stale duplicate WAL records (even if retained alongside committed SSTables) can never enter `active_mem` and shadow newer SSTable puts/deletes in `DB::Get()`.
6. **Multi-threaded `kSync` / `kGroupCommit` `ACK` ordering**
   - Confirmed in `DB::Impl::Write()`: for both `SyncMode::kSync` and `SyncMode::kGroupCommit`, `need_sync` is `true`, `wal->Sync()` (`FsyncFile`) completes before `cur_mem->Add(...)` and `latest_seq.store(..., memory_order_release)`, and every waiter in the batch remains blocked until both durability and MemTable visibility finish.

---

## 2. Deterministic Atomic-Boundary Fault-Injection Hooks

A minimal, disabled-by-default fault-injection hook interface lives in `include/lsm/fault_injection.h` + `src/fault_injection.cc`. An `std::atomic<FaultInjectionCallback>` stores `nullptr` when unset; the hot path performs a single relaxed atomic load and branches out only when a callback is registered (zero allocations, zero locks, zero behavior change in production).

Checkpoints:

| Checkpoint | Trigger location | Crash window modeled |
|---|---|---|
| `kAfterSstTmpWrite` | `SSTableBuilder::Finish()` after `WriteAll` + `FsyncFile` + `CloseFd`, **before** `rename(tmp, final)` | Leftover `*.sst.tmp` from flush or compaction |
| `kAfterSstRename` | `SSTableBuilder::Finish()` after `rename(tmp, final)` + `FsyncDir`, **before** `MANIFEST` `LogAndApply()` | Complete orphan `*.sst` not referenced by `MANIFEST` |
| `kAfterManifestSync` | `VersionSet::Recover()` after `WriteSnapshotManifest()` (`MANIFEST-<new>.tmp` synced, renamed, dir synced), **before** `SetCurrentFile()` | Complete unreferenced `MANIFEST-<new>` while `CURRENT` still points to `MANIFEST-<old>` |
| `kAfterFlushManifestCommit` | `DB::Impl::ExecuteFlush()` after `LogAndApply()` fsyncs `MANIFEST` and installs the new `Version`, **before** `UnlinkIfPresent(old_wal_path)` | Committed flush with old WAL still present on disk |

If a registered callback returns `true` (fault triggered), the hook returns `Status::IOError("injected fault: ...")` so tests can deterministically abort the operation at the exact boundary and simulate abrupt termination without mutating subsequent on-disk state.

---

## 3. Real `fork()` + `execv()` + `SIGKILL` Architecture

Two standalone executables implement true process-level crash testing:

- **`lsm_crash_worker`**:
  - Invoked strictly via `fork()` + `execv()` from the driver (never calling `fork()` after DB threads spawn).
  - Opens `<db_dir>` with aggressive compaction settings:
    - `memtable_size_bytes = 32 KiB`
    - `l0_compaction_trigger = 4`
    - `l1_max_bytes = 128 KiB`
    - `level_size_multiplier = 4`
    - `max_sstable_bytes = 32 KiB`
  - Runs `4` writer threads owning **disjoint key shards** (`k_w<tid>_<idx>`) issuing `Put` (values 32 B–1 KiB) and `Delete` (including explicit delete-heavy waves targeting previously written keys across L1/L2), plus `2` concurrent reader/range-scanner threads asserting absence of corruption and unexpected errors live.
  - Streams unbuffered framed binary events over `--ack-fd` via direct looping `::write()` (little-endian framing, zero `stdio` buffering):
    - `header`: `[event_type:1 | op_type:1 | key_len:4 | val_len:4 | counter_a:8 | counter_b:8]` followed by raw `key` and `value` bytes.
    - `INTENT(key, op_type, value)` written **before** calling `DB::Put()` / `DB::Delete()`.
    - `ACK(key, op_type, value)` written **immediately after** `DB::Put()` / `DB::Delete()` returns `Status::Ok()`.
    - `PHASE(flush_count, compaction_count)` emitted whenever background flush/compaction counters advance so the driver can target active flush and compaction windows.
  - Supports `--sync-mode=sync` (`SyncMode::kSync`) and `--sync-mode=group_commit` (`SyncMode::kGroupCommit`), plus `--delete-wave` to bias cycles toward deleting existing older keys.

- **`lsm_crash_harness`**:
  - Runs `--cycles` (default `100`) consecutive crash-restart cycles against the **same persistent `<db_dir>`**.
  - Per cycle:
    1. Creates a pipe (`pipe2` / `pipe` with `O_CLOEXEC` on read end, worker inherits write end as `--ack-fd`), spawns `lsm_crash_worker` via `fork()` + `execv()`.
    2. Continuously drains framed events into the oracle until the chosen kill trigger fires:
       - ~50% random jitter during active writes (`5–150 ms`).
       - ~25% triggered on flush activity (`0–5 ms` jitter).
       - ~25% triggered on compaction activity (`0–10 ms` jitter).
       - Bounded fallback timeout so cycles never hang if a DB has not yet flushed/compacted.
    3. Sends `::kill(child_pid, SIGKILL)`, drains any remaining bytes buffered in the pipe until EOF, and reaps via `::waitpid()`, asserting `WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL` (never a segfault/abort/clean error exit).
    4. Reopens `<db_dir>` via `DB::Open()` and verifies:
       - Every key ever touched via point-read `Get(k)`:
         - No in-flight op → MUST match `committed[k]` exactly (value or `NotFound`). Mismatch = lost acknowledged key or ghost resurrected delete.
         - In-flight op present → MUST match either `committed[k]` OR the exact complete in-flight op (never a stale older value, never partial/torn bytes). Updates `committed[k]` to the recovered state before the next cycle.
       - Full `DB::NewIterator()` scan matches the recovered oracle exactly with zero unexpected extra or deleted keys.
       - Zero leftover `*.tmp` files in `<db_dir>`.
       - Non-overlapping L1+ sorted level invariants validated via `VersionSet::Recover()` / level stats (wait: checked directly on the recovered directory's `CURRENT`+`MANIFEST` and `GetLevelStats()`).
    5. Closes DB cleanly and proceeds to the next cycle so SSTables and levels accumulate across all 100 crashes.

---

## 4. Linearizable Crash Oracle Invariant

Because each writer thread `tid ∈ [0, 4)` exclusively owns disjoint shard `k_w<tid>_*`, operations on any single key `k` execute strictly sequentially in a single thread:

- At most one `INTENT(k, op, val)` may be in flight at any instant.
- Before `SIGKILL`, every prior `INTENT` received a matching `ACK`, advancing `committed[k]`.
- At `SIGKILL`, the valid linearized state for every key `k` is:
  - `{ committed[k] }` if `in_flight[k]` is empty.
  - `{ committed[k], in_flight[k] }` if `in_flight[k]` is present.

---

## 5. Verification Gates

1. **Deterministic Fault-Injection Tests (`tests/crash_fault_injection_test.cc`)**:
   - Pass under both `asan-ubsan` and `tsan` for all 4 hook boundaries plus leftover `CURRENT.tmp`, `MANIFEST-999999.tmp`, orphan `999999.sst`, orphan `MANIFEST-999999`, truncated WAL tail alongside committed SSTables, and live WAL ID > manifest `next_file_id` recovery.
2. **Real `SIGKILL` Crash-Injection Harness (`lsm_crash_harness`)**:
   - `release` build: `100/100` cycles in `SyncMode::kSync` mode.
   - `release` build: `30/30` cycles in `SyncMode::kGroupCommit` mode.
   - Hard gates: `0` lost acknowledged keys, `0` ghost resurrected deletes, `0` corrupted values, `0` leftover `*.tmp` files, `100%` of children reaped via `SIGKILL`.
3. **Full Regression Suite**:
   - All M1–M4 CTest targets pass on both `asan-ubsan` and `tsan` (`setarch x86_64 -R`).

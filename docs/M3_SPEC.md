# Milestone 3 Specification (`docs/M3_SPEC.md`)

> Scope: Atomic `MANIFEST`/`CURRENT` metadata state machine, immutable MemTable with dedicated background flush thread, leveled compaction (`L0 -> L1 -> L2 -> L3`), snapshot-safe tombstone garbage collection, Snapshot API, and crash orphan garbage collection.
> All code follows `.agent/rules/lsm-engine.md` (C++20, `-Wall -Wextra -Wpedantic -Werror`, explicit little-endian encoding with no `reinterpret_cast` disk I/O, strict POSIX `fsync(file) -> rename -> fsync(dir)` durability, explicit `Status` returns).

---

## Component 1: `MANIFEST` / `CURRENT` & `VersionSet`

- **File Naming**
  - `MANIFEST-XXXXXX`: 6-digit zero-padded append-only metadata log.
  - `CURRENT`: single-line text pointer (`"MANIFEST-XXXXXX\n"`).
  - `XXXXXX.wal` / `XXXXXX.sst`: 6-digit zero-padded WAL and SSTable files (note: on a fresh DB, `MANIFEST-000001` and `000001.wal` use distinct prefixes with `next_file_id = 2`, preserving compatibility with M1 recovery tests).

- **`MANIFEST` Record Layout (explicit little-endian)**
  ```text
  [crc32c:4 | payload_len:4 | payload_bytes...]
  ```
  - `crc32c` covers bytes `[4 .. end)` (`[payload_len | payload_bytes]`).
  - Maximum record size cap: `64 MiB`.
  - Tagged fields inside `payload_bytes`:
    - `kNextFileId (1)`: `[tag:1 | uint64:8]`
    - `kLastSequence (2)`: `[tag:1 | uint64:8]`
    - `kLogNumber (3)`: `[tag:1 | uint64:8]`
    - `kAddFile (4)`: `[tag:1 | level:4 | file_id:8 | file_size:8 | min_len:4 | min_user_key | max_len:4 | max_user_key | min_seq:8 | max_seq:8]`
    - `kDeleteFile (5)`: `[tag:1 | level:4 | file_id:8]`

- **`CURRENT` Atomic Swap Protocol**
  - Write `"MANIFEST-XXXXXX\n"` to `CURRENT.tmp` → `WriteAll` → `fsync(tmp_fd)` → `close(tmp_fd)` → `rename("CURRENT.tmp", "CURRENT")` → `fsync(db_dir)`.

- **`Version` Invariants (immutable snapshot held via `std::shared_ptr<const Version>`)**
  - `levels[0]`: sorted newest-`file_id`-first (descending); overlapping key ranges allowed.
  - `levels[1 .. num_levels - 1]`: sorted strictly ascending by `min_user_key` with **non-overlapping** ranges (`file[i].max_user_key < file[i+1].min_user_key`).
  - `FindFileInSortedLevel(level, user_key)`: binary search locating **at most 1** SSTable per level `>= 1`.
  - `HasOverlapInDeeperLevels(target_level, user_key)`: returns `true` iff any level `> target_level` contains a file covering `user_key`.

- **Recovery & Durability**
  - `VersionSet::Recover(db_dir)`: if `CURRENT` exists, replays the active manifest (truncating a torn trailing record via `ftruncate` + `fsync`, returning `Status::Corruption` on mid-file corruption or invalid tags), opens `SSTableReader`s for all surviving committed files, validates level invariants, compacts state into a fresh `MANIFEST-<new_id>`, and atomically swaps `CURRENT`.
  - `VersionSet::LogAndApply(edit)`: appends serialized edit and calls `fsync(manifest_fd)` **before** installing the new immutable `Version` in memory.

---

## Component 2: Leveled Compaction & Tombstone GC

- **Configuration Defaults (`Options`)**
  - `num_levels = 4` (`L0..L3`)
  - `l0_compaction_trigger = 4`
  - `l1_max_bytes = 10 MiB`
  - `level_size_multiplier = 10` (level `L >= 1` cap: `l1_max_bytes * multiplier^(L-1)`)
  - `max_sstable_bytes = 2 MiB`

- **Compaction Picker (`PickCompaction`)**
  - Priority 1: if `L0.size() >= l0_compaction_trigger`, select all `L0` files + all overlapping `L1` files (`target_level = 1`).
  - Priority 2: find level `L` in `[1, num_levels - 2]` with highest `score = total_bytes(L) / max_bytes(L) >= 1.0`; pick 1 file from `L` (round-robin cursor) + all overlapping files in `L + 1` (`target_level = L + 1`).

- **Merge & Drop Rules (`RunCompaction`)**
  - k-way merge via `MergingIterator` over all input SSTables.
  - Let `oldest_snapshot_seq` be the minimum active pinned snapshot sequence (or current `latest_seq` if no snapshots exist).
  - **Overwritten version GC:** for identical `user_key` ordered `seq_no DESC`, once an entry with `seq_no <= oldest_snapshot_seq` has been seen, drop all older entries for that `user_key`.
  - **Tombstone GC:** drop a `kDelete` entry iff `seq_no <= oldest_snapshot_seq` AND `!version->HasOverlapInDeeperLevels(target_level, user_key)`. Otherwise keep it so deeper levels or snapshots are never resurrected.
  - **Output SSTable splitting:** roll over to a new output SSTable when estimated size `>= max_sstable_bytes`, **only at a `user_key` boundary**.
  - Output SSTables are written atomically (`write-tmp -> fsync -> close -> rename -> fsync(dir)`).
  - Obsolete input SSTables are unlinked only **after** `VersionSet::LogAndApply(edit)` `fsync()`s the manifest and installs the new `Version`. Open `SSTableReader` fds remain valid on POSIX until the last `std::shared_ptr<const Version>` drops.

---

## Component 3: Background Flush, Compaction, Snapshots & Startup GC

- **Snapshot API:** `DB::GetSnapshot()` / `DB::ReleaseSnapshot(const Snapshot*)` tracked in an active multiset so compaction reads the exact `oldest_snapshot_seq`.
- **Active + Immutable MemTable:** dedicated background worker (`bg_worker_`) flushes `imm_mem_` to `L0` (with `LogAndApply(+L0, log_number = active_wal_id)` then old WAL unlink) and runs leveled compactions without blocking writes or readers. Backpressure stalls writers only when `active_mem_` fills while `imm_mem_` is still flushing.
- **Multi-Level Read Path:** snapshot `(active_mem_, imm_mem_, current_version_, read_seq)` briefly under mutex, then search lock-free: `active_mem_` → `imm_mem_` → `L0` newest-to-oldest → `L1+` binary search (≤ 1 SSTable per level).
- **Startup Orphan GC (`DB::Open`):** after `VersionSet::Recover()`, delete orphan `*.tmp`, unreferenced `*.sst`, obsolete `*.wal` (`id < log_number`), and obsolete old `MANIFEST-*` files, then `fsync(db_dir)`. Replay remaining WALs (`id >= log_number`) oldest-to-newest.

---

## Verification Gates (ASan+UBSan and TSan)

1. `MANIFEST` round-trip, torn-tail truncation, mid-file corruption detection, and L1+ non-overlapping binary search (`tests/manifest_test.cc`).
2. Multi-level cascade populating `L0`, `L1`, `L2` with strictly non-overlapping `L1`/`L2` ranges and full model equality live & after reopen.
3. Zero ghost resurrection: delete `L2` keys, flush + compact `L0 -> L1` only (tombstones retained, keys remain `NotFound`), then compact to bottommost level (tombstones reclaimed, disk bytes decrease).
4. Snapshot pinning: versions visible to `snap1`/`snap2` survive compaction down to bottommost level and are reclaimed once snapshots are released.
5. Startup orphan GC: fake `*.sst`, `*.sst.tmp`, and obsolete `*.wal` deleted on reopen while live data remains intact.
6. Concurrent background compaction stress under TSan (4 writers + 4 point readers + 2 range scanners) with zero data races/leaks and exact post-reopen consistency.

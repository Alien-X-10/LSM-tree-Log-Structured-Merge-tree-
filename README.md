# lsm-tree

A crash-safe, multi-threaded **C++20 LSM-Tree storage engine** built from scratch on POSIX primitives with zero external runtime dependencies (GoogleTest is used for tests only). Compiled strictly under `-Wall -Wextra -Wpedantic -Werror`, verified under both **ASan+UBSan** and **ThreadSanitizer (TSan)**, and stress-tested across **130 consecutive real `fork()` + `execv()` + `SIGKILL` crash cycles** with zero lost acknowledged keys, zero ghost resurrected deletes, and zero corrupted values.

---

## Architecture

```text
  Put / Delete (kNone | kSync | kGroupCommit)
       │
       ▼
 ┌───────────────┐      ┌────────────────────────────────────────┐
 │  WAL Writer   │─────►│ Active MemTable (4 KB Arena + Lock-Free│
 │ 25B LE Header │      │ SkipList, height=12, acquire/release)  │
 │   + CRC32C    │      └──────────────────┬─────────────────────┘
 └───────────────┘                         │ freeze on memtable_size_bytes
                                           ▼
                        ┌────────────────────────────────────────┐
                        │ Immutable MemTable                     │
                        └──────────────────┬─────────────────────┘
                                           │ background flush thread
                                           ▼
      ┌──────────────────────────────────────────────────────────┐
      │ VersionSet (MANIFEST-XXXXXX + atomic CURRENT pointer)    │
      │                                                          │
      │  L0: [SST] [SST] [SST] [SST]   (overlapping, newest-ID)  │
      │               │ compact when L0 >= l0_compaction_trigger │
      │               ▼                                          │
      │  L1: [ a..f ] [ g..m ] [ n..z ] (sorted, non-overlapping)│
      │               │ compact when bytes(L) >= max_bytes(L)    │
      │               ▼                                          │
      │  L2: [ ...  ] [ ...  ] [ ...  ] [ ...  ]                 │
      │  L3: [ ...  ] [ ...  ] [ ...  ] [ ...  ] [ ...  ]        │
      └──────────────────────────────────────────────────────────┘

  Get / NewIterator:
    Snapshot (active_mem, imm_mem, shared_ptr<const Version>, read_seq)
      -> Active MemTable -> Immutable MemTable -> L0 (newest first)
      -> L1+ binary search (<= 1 SSTable/level) -> Bloom filter -> pread(4 KB block)
```

Key design highlights:
- **Lock ordering:** strict DAG (`write_mu -> manifest_mu -> state_mu`); readers execute `pread()` and SkipList traversal lock-free over immutable `std::shared_ptr<const Version>` snapshots.
- **Canonical MVCC `InternalKey`:** `[user_key bytes | packed_tag:8 (LE)]` where `packed_tag = (seq_no << 8) | op_type` orders `user_key ASC`, `seq_no DESC`, `op_type DESC`.
- **Snapshot-safe leveled compaction:** k-way merge via `MergingIterator` retains overwritten versions visible to any pinned `Snapshot` and drops tombstones only when `seq_no <= oldest_snapshot_seq` **and** no deeper level overlaps `user_key`.
- **Zero-overhead telemetry & fault hooks:** `DB::GetStats()` tracks cumulative WA/SA and live+retired reader Bloom/block-read counters via `std::atomic`; optional disabled-by-default fault-injection hooks allow deterministic testing at exact atomic boundaries.

---

## On-Disk Binary Formats

All integers are encoded and decoded explicitly in **little-endian** (no `reinterpret_cast` struct I/O). Every record/block carries a pure C++20 **CRC32C** (Castagnoli `0x82F63B78`) checksum.

| Artifact | Layout | Integrity / Notes |
|---|---|---|
| **WAL record** (`XXXXXX.wal`) | `[crc32c:4 \| payload_len:4 \| op:1 \| seq_no:8 \| key_len:4 \| val_len:4 \| key \| value]` | 25-byte header; CRC32C covers bytes `[4..end)`; 64 MiB cap; torn-tail `ftruncate` + `fsync`, mid-file `Corruption`. |
| **Data / Index block** | `[entry_0 ... entry_{N-1} \| offset_0:4 ... offset_{N-1}:4 \| num_entries:4 \| crc32c:4]` | Target 4 KiB; entry = `[key_len:4 \| val_len:4 \| key \| value]`; O(log N) binary-search `Seek()`. |
| **Bloom filter block** | `[num_hashes:1 \| bitset_bytes... \| crc32c:4]` | Kirsch-Mitzenmacher double hashing over **user keys only**; `bits_per_key = 0` disables filtering. |
| **SSTable footer** (`XXXXXX.sst`) | `[filter_off:8 \| filter_sz:8 \| index_off:8 \| index_sz:8 \| magic:8 \| crc32c:4 \| reserved:4]` | Fixed 48 bytes; magic `0x4C534D5452454531` (`"LSMTREE1"`); CRC32C covers `[0..40)`. |
| **`MANIFEST` record** (`MANIFEST-XXXXXX`) | `[crc32c:4 \| payload_len:4 \| tagged_edit_fields...]` | Tags: `kNextFileId(1)`, `kLastSequence(2)`, `kLogNumber(3)`, `kAddFile(4)`, `kDeleteFile(5)`; 64 MiB cap. |
| **`CURRENT`** | `"MANIFEST-XXXXXX\n"` | Atomically swapped via `CURRENT.tmp` → `fsync` → `rename` → `fsync(dir)`. |

---

## Crash Safety & M4 Audit Findings

Every durable file creation and metadata swap enforces looped `write()`/`read()` (handling short I/O and `EINTR`) and `fsync(file_fd)` → `rename()` → `fsync(parent_dir_fd)`.

On startup, `DB::Open()` recovers `VersionSet` from `CURRENT` + `MANIFEST`, validates level invariants (strictly descending L0 IDs; sorted non-overlapping L1+ ranges), sweeps orphan `*.tmp`, unreferenced `*.sst`, obsolete `*.wal` (`id < log_number`), and unreferenced `MANIFEST-*` files, syncs the directory, and replays live WALs oldest-to-newest.

**Three real crash-window bugs caught and hardened during the M4 audit:**
1. **Live WAL file-ID collision (`src/storage/version_set.cc`):** `VersionSet::Recover()` previously excluded surviving `*.wal` files (`id >= recovered_log_number`) when computing `max_seen_id`. If background compaction allocated SSTable IDs before `FreezeMemTableLocked()` allocated a higher WAL ID and `SIGKILL` struck before either committed to `MANIFEST`, recovery reset `next_file_id_` below `active_wal_id` — allowing a later freeze to reuse the active WAL ID and unlink the active WAL during flush. Fixed by folding live `*.wal` IDs into `max_seen_id` (with overflow guard) so `final_next_id > new_manifest_id > active_wal_id`.
2. **Non-atomic snapshot manifest creation (`src/storage/version_set.cc`):** `VersionSet::WriteSnapshotManifest()` previously wrote directly to `MANIFEST-XXXXXX`. Fixed to write `MANIFEST-XXXXXX.tmp` → `fsync(fd)` → `rename(tmp, final)` → `fsync(dir)` (keeping `fd` open across rename).
3. **Stale duplicate WAL replay shadowing SSTables (`src/db.cc`):** `DB::Open()` now skips replayed WAL records with `record.seq_no <= versions->last_sequence()`, guaranteeing stale duplicate WAL entries can never enter `active_mem` and shadow newer SSTable puts/deletes in `DB::Get()`.

---

## Empirical Verification & Benchmarks

### Real `fork()` + `execv()` + `SIGKILL` Crash Harness (M4, `release`)

Four writer threads own disjoint key shards (`k_w<tid>_<idx>`) and stream unbuffered framed `INTENT` / `ACK` / `PHASE` events over a POSIX pipe before/after `DB::Put`/`DB::Delete` returns `Status::Ok()`. After `::kill(pid, SIGKILL)` and `::waitpid()`, the driver reopens the persistent database and verifies every key ever touched (both `Get()` and full `NewIterator()`), zero leftover `*.tmp` files, and non-overlapping L1+ invariants.

| Sync Mode | Cycles Passed | Mid-Write / Mid-Flush / Mid-Compaction | Acked Puts | Acked Deletes | Max Level | Lost Acks | Ghost Deletes | Corrupt Values | Leftover `.tmp` | Elapsed |
|---|---:|---|---:|---:|---|---:|---:|---:|---:|---:|
| `kSync` | **100 / 100** | 65 / 23 / 12 | 2,902 | 1,715 | L2 | **0** | **0** | **0** | **0** | 46.99 s |
| `kGroupCommit` | **30 / 30** | 16 / 7 / 7 | 1,301 | 503 | L2 | **0** | **0** | **0** | **0** | 6.77 s |

### YCSB Workloads & Ablation Suite (M5, `release`)

Host: `Intel(R) Core(TM) i3-10110U @ 2.10GHz` (4 cores, `5.7Gi` RAM), `g++ 13.3.0`, Linux `6.18.58.1-microsoft-standard-WSL2`, `/tmp` ext4 (`/dev/sdd`). Raw CSVs and full tables live in [docs/benchmarks/RESULTS.md](docs/benchmarks/RESULTS.md).

#### Suite A — YCSB Workloads (`bloom=10`, `sync=none`, `memtable=512 KiB`, `l0_trigger=4`, `50k` keys, `256 B` values)

| Label | Dist | Ops | Ops/sec | p50 (µs) | p95 (µs) | p99 (µs) | p99.9 (µs) | Total WA | SST WA | SA | Dir SA | Block Reads/op | Max Level | Flushes | Compactions |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|---:|---:|
| `load_seq` | uniform | 50,000 | 139378.5 | 2.70 | 7.10 | 22.80 | 151.40 | 4.576 | 3.484 | 1.093 | 1.094 | 0.1461 | L3 | 33 | 34 |
| `load_rand` | uniform | 50,000 | 62566.0 | 3.80 | 7.20 | 25.60 | 199.20 | 4.667 | 3.575 | 1.093 | 1.094 | 0.1763 | L2 | 33 | 18 |
| `write_heavy_unif` | uniform | 50,000 | 49612.5 | 3.90 | 19.20 | 35.40 | 119.80 | 6.853 | 5.761 | 1.366 | 1.368 | 0.4617 | L3 | 27 | 28 |
| `balanced_unif` | uniform | 50,000 | 81341.3 | 11.40 | 22.10 | 44.00 | 154.90 | 6.927 | 5.835 | 1.357 | 1.359 | 0.6620 | L3 | 17 | 24 |
| `balanced_zipf` | zipfian | 50,000 | 112811.4 | 3.30 | 17.90 | 35.20 | 118.10 | 4.195 | 3.103 | 1.242 | 1.244 | 0.3259 | L3 | 17 | 12 |
| `read_heavy_unif` | uniform | 50,000 | 70173.9 | 12.90 | 19.00 | 38.60 | 125.00 | 2.185 | 1.093 | 1.149 | 1.150 | 0.9381 | L3 | 2 | 0 |
| `read_heavy_zipf` | zipfian | 50,000 | 130244.8 | 10.90 | 15.20 | 28.90 | 64.30 | 2.183 | 1.091 | 1.149 | 1.150 | 0.5302 | L3 | 2 | 0 |
| `scan_heavy_unif` | uniform | 20,000 | 4103.0 | 227.80 | 411.60 | 533.00 | 7042.60 | 2.185 | 1.093 | 1.116 | 1.117 | 17.7456 | L3 | 1 | 0 |
| `negative_lookup_unif` | uniform | 50,000 | 1453036.4 | 0.40 | 0.80 | 1.40 | 18.60 | 0.000 | 0.000 | 1.093 | 1.094 | 0.0074 | L3 | 0 | 0 |

#### Suite B — Bloom Filter Ablation (`50k` keys, `25k` ops, uniform, interleaved absent keys inside SSTable bounds)

| Label | Workload | Bloom Bits | Ops/sec | p50 (µs) | p99 (µs) | Bloom Skip % | Block Reads/op | I/O Reduction % | SST Bytes | SST Overhead vs 0 |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| `neg_bloom_0` | `negative_lookup` | 0 | 80728.3 | 11.70 | 31.60 | 0.00% | 0.9994 | 0.00% | 14,801,809 | +0.00% |
| `rh_bloom_0` | `read_heavy` | 0 | 81730.8 | 11.70 | 32.10 | 0.00% | 0.9366 | 0.00% | 15,177,749 | +0.00% |
| `neg_bloom_10` | `negative_lookup` | 10 | 1955707.1 | 0.40 | 0.80 | 99.16% | 0.0084 | 99.16% | 14,864,433 | +0.42% |
| `rh_bloom_10` | `read_heavy` | 10 | 85787.5 | 11.20 | 30.30 | 0.00% | 0.9366 | 0.00% | 15,241,941 | +0.42% |
| `neg_bloom_14` | `negative_lookup` | 14 | 1912733.4 | 0.40 | 0.80 | 99.83% | 0.0017 | 99.83% | 14,889,310 | +0.59% |
| `rh_bloom_14` | `read_heavy` | 14 | 56731.1 | 13.60 | 42.80 | 0.00% | 0.9366 | 0.00% | 15,267,446 | +0.59% |

#### Suite C — Durability / Sync Mode Ablation (`load_rand`, `50k` keys, `256 B` values)

| Label | Sync Mode | Threads | Ops | Ops/sec | p50 (µs) | p95 (µs) | p99 (µs) | p99.9 (µs) | Total WA | SST WA | Elapsed (s) |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| `sync_none_1t` | `none` | 1 | 20,000 | 173554.8 | 3.10 | 6.10 | 16.60 | 109.90 | 3.675 | 2.583 | 0.115 |
| `sync_group_commit_8t` | `group_commit` | 8 | 20,000 | 3590.7 | 1642.30 | 3989.20 | 7057.10 | 17048.40 | 4.157 | 3.065 | 5.570 |
| `sync_fsync_1t` | `sync` | 1 | 2,000 | 712.3 | 1260.60 | 1992.50 | 2884.60 | 8946.60 | 2.185 | 1.093 | 2.808 |

#### Suite D — Leveled Compaction Trigger Ablation (`l0_trigger = 2, 4, 8`, `50k` keys, `50k` ops, uniform)

| Label | Workload | L0 Trigger | Ops/sec | p99 (µs) | Total WA | SST WA | SA | Block Reads/op | Max Level | Compactions |
|---|---|---:|---:|---:|---:|---:|---:|---:|---|---:|
| `load_l0_2` | `load_rand` | 2 | 71123.5 | 23.30 | 4.730 | 3.639 | 1.093 | 0.1801 | L2 | 18 |
| `rh_l0_2` | `read_heavy` | 2 | 76753.9 | 32.20 | 6.992 | 5.900 | 1.142 | 0.9537 | L3 | 3 |
| `load_l0_4` | `load_rand` | 4 | 62374.7 | 22.40 | 4.205 | 3.114 | 1.213 | 0.1435 | L2 | 18 |
| `rh_l0_4` | `read_heavy` | 4 | 77560.0 | 31.30 | 2.185 | 1.093 | 1.149 | 0.9381 | L3 | 0 |
| `load_l0_8` | `load_rand` | 8 | 95763.6 | 19.80 | 4.205 | 3.113 | 1.123 | 0.1469 | L2 | 18 |
| `rh_l0_8` | `read_heavy` | 8 | 78131.6 | 32.20 | 2.185 | 1.093 | 1.149 | 0.9380 | L3 | 0 |

---

## Design Trade-Offs & Honest Limitations

- **WSL2 storage virtualization:** `fsync()` benchmarks ran on ext4 inside WSL2 over a virtualized Windows disk. Absolute `kSync`/`kGroupCommit` latency and throughput reflect WSL2 barrier behavior rather than bare-metal NVMe with `O_DIRECT`, while relative ratios (e.g., `5.04×` group-commit speedup over single-thread `kSync`, `99.16%–99.83%` Bloom I/O reduction) reflect engine mechanics.
- **No user-space block cache yet:** Every SSTable data-block read issues `pread()` and CRC32C verification (relying on the OS page cache). Adding an LRU/sharded block cache would substantially improve `scan_heavy` and hot `read_heavy` throughput.
- **No prefix compression or block compression:** SSTable data blocks store uncompressed entries for clarity and strict simplicity (`SA ≈ 1.09–1.37`).
- **Single-node embedded engine:** No replication, distributed consensus, or multi-column-family support.
- **Unbounded WAL batching not yet separated from `write_mu`:** `DB::Impl::Write()` holds `committing = true` across WAL append, `fsync()`, and MemTable insert; a decoupled pipelined group-commit leader could raise multi-writer throughput further.

---

## Reproducible Build, Test & Benchmark Commands

Requires Linux (or WSL2), CMake >= 3.20, Ninja, and a C++20 compiler (`g++`).

```bash
# Configure, build, and test ASan + UBSan
cmake --preset asan-ubsan
cmake --build --preset asan-ubsan -j$(nproc)
ctest --preset asan-ubsan --output-on-failure -j$(nproc)

# Configure, build, and test ThreadSanitizer (ASLR disabled for TSan mapping)
cmake --preset tsan
setarch x86_64 -R cmake --build --preset tsan -j$(nproc)
setarch x86_64 -R ctest --preset tsan --output-on-failure -j$(nproc)

# Release build + 100-cycle real SIGKILL crash harness
cmake --preset release
cmake --build --preset release -j$(nproc)
/tmp/lsm-build/release/lsm_crash_harness --cycles 100 --sync-mode sync
/tmp/lsm-build/release/lsm_crash_harness --cycles 30 --sync-mode group_commit

# Reproduce M5 YCSB + ablation benchmark suite
bash scripts/run_benchmarks.sh
```

## Specifications

- [docs/M1_SPEC.md](docs/M1_SPEC.md) — Coding, CRC32C, WAL, Arena, SkipList, MemTable
- [docs/M2_SPEC.md](docs/M2_SPEC.md) — InternalKey, Bloom filter, 4 KB blocks, SSTable, MergingIterator
- [docs/M3_SPEC.md](docs/M3_SPEC.md) — `MANIFEST`/`CURRENT`, VersionSet, leveled compaction, snapshots
- [docs/M4_SPEC.md](docs/M4_SPEC.md) — Recovery audit, fault-injection hooks, `SIGKILL` crash harness
- [docs/M5_SPEC.md](docs/M5_SPEC.md) — Telemetry counters, WA/SA formulas, ablation suite

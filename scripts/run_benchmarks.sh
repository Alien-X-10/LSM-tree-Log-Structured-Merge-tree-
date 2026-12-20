#!/usr/bin/env bash
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${BUILD_DIR:-/tmp/lsm-build/release}"
BENCH_BIN="${BUILD_DIR}/lsm_bench"
OUT_DIR="${REPO_ROOT}/docs/benchmarks"
WORK_ROOT="$(mktemp -d /tmp/lsm-bench-suite-XXXXXX)"

cleanup() {
  rm -rf "${WORK_ROOT}"
}
trap cleanup EXIT

if [[ ! -x "${BENCH_BIN}" ]]; then
  echo "Building release target lsm_bench..."
  cmake --build "${BUILD_DIR}" --target lsm_bench -j"$(nproc)" > /tmp/m5_build_release.log 2>&1 || {
    tail -n 60 /tmp/m5_build_release.log
    exit 1
  }
fi

mkdir -p "${OUT_DIR}"
rm -f "${OUT_DIR}/suite_a_ycsb.csv" \
      "${OUT_DIR}/suite_b_bloom.csv" \
      "${OUT_DIR}/suite_c_sync.csv" \
      "${OUT_DIR}/suite_d_l0_trigger.csv" \
      "${OUT_DIR}/host_info.txt"

{
  echo "date_utc: $(date -u '+%Y-%m-%dT%H:%M:%SZ')"
  echo "kernel: $(uname -srmo)"
  echo "cpu_model: $(lscpu | awk -F: '/Model name/ {sub(/^[ \t]+/, "", $2); print $2; exit}')"
  echo "cpu_cores: $(nproc)"
  echo "memory_total: $(free -h | awk '/^Mem:/ {print $2}')"
  echo "compiler: $(g++ --version | head -n 1)"
  echo "tmp_fs: $(df -T /tmp | awk 'NR==2 {print $2 " (" $1 ")"}')"
} > "${OUT_DIR}/host_info.txt"

COMMON=(--num-keys 50000 --value-size 256 --memtable-kb 512 --l1-mb 2 --level-mult 4 --max-sst-kb 512 --seed 42)

echo "=== Suite A: YCSB Workloads ==="
A_CSV="${OUT_DIR}/suite_a_ycsb.csv"
"${BENCH_BIN}" "${COMMON[@]}" --db-dir "${WORK_ROOT}/a_load_seq"   --workload load_seq        --dist uniform --sync-mode none --ops 50000 --l0-trigger 4 --bloom-bits 10 --csv "${A_CSV}" --label "load_seq"
"${BENCH_BIN}" "${COMMON[@]}" --db-dir "${WORK_ROOT}/a_load_rand"  --workload load_rand       --dist uniform --sync-mode none --ops 50000 --l0-trigger 4 --bloom-bits 10 --csv "${A_CSV}" --label "load_rand"
"${BENCH_BIN}" "${COMMON[@]}" --db-dir "${WORK_ROOT}/a_wh_unif"    --workload write_heavy     --dist uniform --sync-mode none --ops 50000 --l0-trigger 4 --bloom-bits 10 --csv "${A_CSV}" --label "write_heavy_unif"
"${BENCH_BIN}" "${COMMON[@]}" --db-dir "${WORK_ROOT}/a_bal_unif"   --workload balanced        --dist uniform --sync-mode none --ops 50000 --l0-trigger 4 --bloom-bits 10 --csv "${A_CSV}" --label "balanced_unif"
"${BENCH_BIN}" "${COMMON[@]}" --db-dir "${WORK_ROOT}/a_bal_zipf"   --workload balanced        --dist zipfian --sync-mode none --ops 50000 --l0-trigger 4 --bloom-bits 10 --csv "${A_CSV}" --label "balanced_zipf"
"${BENCH_BIN}" "${COMMON[@]}" --db-dir "${WORK_ROOT}/a_rh_unif"    --workload read_heavy      --dist uniform --sync-mode none --ops 50000 --l0-trigger 4 --bloom-bits 10 --csv "${A_CSV}" --label "read_heavy_unif"
"${BENCH_BIN}" "${COMMON[@]}" --db-dir "${WORK_ROOT}/a_rh_zipf"    --workload read_heavy      --dist zipfian --sync-mode none --ops 50000 --l0-trigger 4 --bloom-bits 10 --csv "${A_CSV}" --label "read_heavy_zipf"
"${BENCH_BIN}" "${COMMON[@]}" --db-dir "${WORK_ROOT}/a_scan_unif"  --workload scan_heavy      --dist uniform --sync-mode none --ops 20000 --l0-trigger 4 --bloom-bits 10 --csv "${A_CSV}" --label "scan_heavy_unif"
"${BENCH_BIN}" "${COMMON[@]}" --db-dir "${WORK_ROOT}/a_neg_unif"   --workload negative_lookup --dist uniform --sync-mode none --ops 50000 --l0-trigger 4 --bloom-bits 10 --csv "${A_CSV}" --label "negative_lookup_unif"

echo "=== Suite B: Bloom Filter Ablation ==="
B_CSV="${OUT_DIR}/suite_b_bloom.csv"
for B in 0 10 14; do
  "${BENCH_BIN}" "${COMMON[@]}" --db-dir "${WORK_ROOT}/b_neg_${B}" --workload negative_lookup --dist uniform --sync-mode none --ops 25000 --l0-trigger 4 --bloom-bits "${B}" --csv "${B_CSV}" --label "neg_bloom_${B}"
  "${BENCH_BIN}" "${COMMON[@]}" --db-dir "${WORK_ROOT}/b_rh_${B}"  --workload read_heavy      --dist uniform --sync-mode none --ops 25000 --l0-trigger 4 --bloom-bits "${B}" --csv "${B_CSV}" --label "rh_bloom_${B}"
done

echo "=== Suite C: Durability / Sync Mode Ablation ==="
C_CSV="${OUT_DIR}/suite_c_sync.csv"
"${BENCH_BIN}" "${COMMON[@]}" --db-dir "${WORK_ROOT}/c_none"  --workload load_rand --dist uniform --sync-mode none         --threads 1 --ops 20000 --l0-trigger 4 --bloom-bits 10 --csv "${C_CSV}" --label "sync_none_1t"
"${BENCH_BIN}" "${COMMON[@]}" --db-dir "${WORK_ROOT}/c_gc"    --workload load_rand --dist uniform --sync-mode group_commit --threads 8 --ops 20000 --l0-trigger 4 --bloom-bits 10 --csv "${C_CSV}" --label "sync_group_commit_8t"
"${BENCH_BIN}" "${COMMON[@]}" --db-dir "${WORK_ROOT}/c_sync"  --workload load_rand --dist uniform --sync-mode sync         --threads 1 --ops 2000  --l0-trigger 4 --bloom-bits 10 --csv "${C_CSV}" --label "sync_fsync_1t"

echo "=== Suite D: Leveled Compaction Trigger Ablation ==="
D_CSV="${OUT_DIR}/suite_d_l0_trigger.csv"
for T in 2 4 8; do
  "${BENCH_BIN}" "${COMMON[@]}" --db-dir "${WORK_ROOT}/d_load_${T}" --workload load_rand  --dist uniform --sync-mode none --ops 50000 --l0-trigger "${T}" --bloom-bits 10 --csv "${D_CSV}" --label "load_l0_${T}"
  "${BENCH_BIN}" "${COMMON[@]}" --db-dir "${WORK_ROOT}/d_rh_${T}"   --workload read_heavy --dist uniform --sync-mode none --ops 50000 --l0-trigger "${T}" --bloom-bits 10 --csv "${D_CSV}" --label "rh_l0_${T}"
done

if command -v python3 >/dev/null 2>&1; then
  python3 "${REPO_ROOT}/scripts/generate_results.py" "${OUT_DIR}"
fi

echo "Done. Results written to ${OUT_DIR}."

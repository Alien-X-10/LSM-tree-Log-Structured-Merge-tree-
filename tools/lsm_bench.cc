#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "lsm/db.h"

namespace {

using namespace lsm;

struct BenchConfig {
  std::filesystem::path db_dir;
  bool temp_db{false};
  uint64_t num_keys{50000};
  uint64_t ops{50000};
  size_t value_size{256};
  std::string workload{"load_rand"};
  std::string dist{"uniform"};
  double zipf_theta{0.99};
  std::string sync_mode_str{"none"};
  SyncMode sync_mode{SyncMode::kNone};
  int threads{1};
  size_t memtable_kb{1024};
  size_t l0_trigger{4};
  size_t l1_mb{2};
  uint64_t level_mult{4};
  size_t max_sst_kb{512};
  size_t bloom_bits{10};
  uint64_t seed{42};
  std::filesystem::path csv_path;
  std::string label;
};

constexpr size_t kKeyLen = 16;

std::string FormatKey(char suffix, uint64_t id) {
  char buf[32];
  std::snprintf(buf, sizeof(buf), "k%014llu%c",
                static_cast<unsigned long long>(id), suffix);
  return std::string(buf, kKeyLen);
}

std::string MakeValue(size_t size, uint64_t seed) {
  std::string out(size, '\0');
  uint64_t x = seed ^ 0x9E3779B97F4A7C15ULL;
  for (size_t i = 0; i < size; ++i) {
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    out[i] = static_cast<char>('a' + ((x * 0x2545F4914F6CDD1DULL) >> 56) % 26);
  }
  return out;
}

inline uint64_t SplitMix64(uint64_t x) noexcept {
  x += 0x9E3779B97F4A7C15ULL;
  x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
  x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
  return x ^ (x >> 31);
}

// Fast deterministic Gray et al. Zipfian generator with SplitMix64 scrambling
// so hot keys spread across the entire SSTable keyspace rather than clustering
// in a single data block.
class ZipfianGenerator {
 public:
  ZipfianGenerator(uint64_t items, double theta)
      : n_(std::max<uint64_t>(items, 1)),
        theta_(theta) {
    if (n_ <= 1 || theta_ <= 0.0) {
      uniform_fallback_ = true;
      return;
    }
    if (std::abs(theta_ - 1.0) < 1e-6) {
      theta_ = 0.999999;
    }
    alpha_ = 1.0 / (1.0 - theta_);
    double zetan = 0.0;
    for (uint64_t i = 1; i <= n_; ++i) {
      zetan += 1.0 / std::pow(static_cast<double>(i), theta_);
    }
    zetan_ = zetan;
    zeta2theta_ = 1.0 + std::pow(0.5, theta_);
    const double n_d = static_cast<double>(n_);
    eta_ = (1.0 - std::pow(2.0 / n_d, 1.0 - theta_)) /
           (1.0 - zeta2theta_ / zetan_);
  }

  uint64_t Next(std::mt19937_64* rng) const noexcept {
    const double u = std::generate_canonical<double, 53>(*rng);
    if (uniform_fallback_) {
      return static_cast<uint64_t>(u * static_cast<double>(n_)) % n_;
    }
    const double uz = u * zetan_;
    uint64_t rank = 0;
    if (uz < 1.0) {
      rank = 0;
    } else if (uz < 1.0 + std::pow(0.5, theta_)) {
      rank = 1;
    } else {
      const double raw =
          static_cast<double>(n_) *
          std::pow(eta_ * u - eta_ + 1.0, alpha_);
      const uint64_t clamped =
          raw <= 0.0 ? 0u : static_cast<uint64_t>(raw);
      rank = std::min<uint64_t>(clamped, n_ - 1);
    }
    return SplitMix64(rank) % n_;
  }

 private:
  uint64_t n_{1};
  double theta_{0.99};
  double alpha_{0.0};
  double zetan_{0.0};
  double zeta2theta_{0.0};
  double eta_{0.0};
  bool uniform_fallback_{false};
};

bool IsValidWorkload(const std::string& w) {
  return w == "load_seq" || w == "load_rand" || w == "write_heavy" ||
         w == "balanced" || w == "read_heavy" || w == "scan_heavy" ||
         w == "negative_lookup";
}

bool NeedsPreload(const std::string& w) {
  return w != "load_seq" && w != "load_rand";
}

bool ParseArgs(int argc, char** argv, BenchConfig* cfg) {
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    auto next_arg = [&]() -> const char* {
      if (i + 1 >= argc) {
        return nullptr;
      }
      return argv[++i];
    };
    if (arg == "--db-dir") {
      const char* v = next_arg();
      if (!v) return false;
      cfg->db_dir = v;
    } else if (arg == "--num-keys") {
      const char* v = next_arg();
      if (!v) return false;
      cfg->num_keys = std::strtoull(v, nullptr, 10);
    } else if (arg == "--ops") {
      const char* v = next_arg();
      if (!v) return false;
      cfg->ops = std::strtoull(v, nullptr, 10);
    } else if (arg == "--value-size") {
      const char* v = next_arg();
      if (!v) return false;
      cfg->value_size = static_cast<size_t>(std::strtoull(v, nullptr, 10));
    } else if (arg == "--workload") {
      const char* v = next_arg();
      if (!v) return false;
      cfg->workload = v;
    } else if (arg == "--dist") {
      const char* v = next_arg();
      if (!v) return false;
      cfg->dist = v;
    } else if (arg == "--zipf-theta") {
      const char* v = next_arg();
      if (!v) return false;
      cfg->zipf_theta = std::strtod(v, nullptr);
    } else if (arg == "--sync-mode") {
      const char* v = next_arg();
      if (!v) return false;
      cfg->sync_mode_str = v;
    } else if (arg == "--threads") {
      const char* v = next_arg();
      if (!v) return false;
      cfg->threads = std::atoi(v);
    } else if (arg == "--memtable-kb") {
      const char* v = next_arg();
      if (!v) return false;
      cfg->memtable_kb = static_cast<size_t>(std::strtoull(v, nullptr, 10));
    } else if (arg == "--l0-trigger") {
      const char* v = next_arg();
      if (!v) return false;
      cfg->l0_trigger = static_cast<size_t>(std::strtoull(v, nullptr, 10));
    } else if (arg == "--l1-mb") {
      const char* v = next_arg();
      if (!v) return false;
      cfg->l1_mb = static_cast<size_t>(std::strtoull(v, nullptr, 10));
    } else if (arg == "--level-mult") {
      const char* v = next_arg();
      if (!v) return false;
      cfg->level_mult = std::strtoull(v, nullptr, 10);
    } else if (arg == "--max-sst-kb") {
      const char* v = next_arg();
      if (!v) return false;
      cfg->max_sst_kb = static_cast<size_t>(std::strtoull(v, nullptr, 10));
    } else if (arg == "--bloom-bits") {
      const char* v = next_arg();
      if (!v) return false;
      cfg->bloom_bits = static_cast<size_t>(std::strtoull(v, nullptr, 10));
    } else if (arg == "--seed") {
      const char* v = next_arg();
      if (!v) return false;
      cfg->seed = std::strtoull(v, nullptr, 10);
    } else if (arg == "--csv") {
      const char* v = next_arg();
      if (!v) return false;
      cfg->csv_path = v;
    } else if (arg == "--label") {
      const char* v = next_arg();
      if (!v) return false;
      cfg->label = v;
    } else {
      return false;
    }
  }

  if (!IsValidWorkload(cfg->workload)) return false;
  if (cfg->dist != "uniform" && cfg->dist != "zipfian") return false;
  if (cfg->num_keys == 0 || cfg->ops == 0 || cfg->threads <= 0) return false;
  if (cfg->memtable_kb == 0 || cfg->l0_trigger == 0 || cfg->l1_mb == 0 ||
      cfg->level_mult == 0 || cfg->max_sst_kb == 0) {
    return false;
  }

  if (cfg->sync_mode_str == "none") {
    cfg->sync_mode = SyncMode::kNone;
  } else if (cfg->sync_mode_str == "sync") {
    cfg->sync_mode = SyncMode::kSync;
  } else if (cfg->sync_mode_str == "group_commit") {
    cfg->sync_mode = SyncMode::kGroupCommit;
  } else {
    return false;
  }

  if (cfg->label.empty()) {
    cfg->label = cfg->workload;
  }
  return true;
}

double Percentile(const std::vector<uint64_t>& sorted_ns, double pct) {
  if (sorted_ns.empty()) {
    return 0.0;
  }
  const double idx_d = (pct / 100.0) * static_cast<double>(sorted_ns.size() - 1);
  const size_t idx = static_cast<size_t>(idx_d);
  return static_cast<double>(sorted_ns[idx]) / 1000.0;
}

void Die(const char* msg, const std::string& detail = {}) {
  std::fprintf(stderr, "lsm_bench error: %s", msg);
  if (!detail.empty()) {
    std::fprintf(stderr, ": %s", detail.c_str());
  }
  std::fprintf(stderr, "\n");
  std::exit(1);
}

}  // namespace

int main(int argc, char** argv) {
  BenchConfig cfg;
  if (!ParseArgs(argc, argv, &cfg)) {
    std::fprintf(
        stderr,
        "Usage: %s [--db-dir P] [--num-keys N] [--ops N] [--value-size B] "
        "[--workload load_seq|load_rand|write_heavy|balanced|read_heavy|"
        "scan_heavy|negative_lookup] [--dist uniform|zipfian] "
        "[--zipf-theta T] [--sync-mode none|sync|group_commit] [--threads T] "
        "[--memtable-kb K] [--l0-trigger N] [--l1-mb M] [--level-mult M] "
        "[--max-sst-kb K] [--bloom-bits B] [--seed S] [--csv P] [--label L]\n",
        argv[0]);
    return 2;
  }

  if (cfg.db_dir.empty()) {
    char tmpl[] = "/tmp/lsm_bench_XXXXXX";
    char* created = ::mkdtemp(tmpl);
    if (created == nullptr) {
      Die("mkdtemp failed");
    }
    cfg.db_dir = created;
    cfg.temp_db = true;
  } else {
    std::error_code ec;
    std::filesystem::remove_all(cfg.db_dir, ec);
    std::filesystem::create_directories(cfg.db_dir, ec);
    if (ec) {
      Die("create_directories failed", ec.message());
    }
  }

  Options opts;
  opts.create_if_missing = true;
  opts.wal_sync_mode = cfg.sync_mode;
  opts.memtable_size_bytes = cfg.memtable_kb * 1024u;
  opts.bloom_bits_per_key = cfg.bloom_bits;
  opts.num_levels = 4u;
  opts.l0_compaction_trigger = cfg.l0_trigger;
  opts.l1_max_bytes = static_cast<uint64_t>(cfg.l1_mb) * 1024u * 1024u;
  opts.level_size_multiplier = cfg.level_mult;
  opts.max_sstable_bytes = static_cast<uint64_t>(cfg.max_sst_kb) * 1024u;

  std::unique_ptr<DB> db;
  Status s = DB::Open(opts, cfg.db_dir, &db);
  if (!s.ok()) {
    Die("DB::Open failed", s.ToString());
  }

  std::vector<std::atomic<uint8_t>> key_seen(cfg.num_keys);
  for (auto& flag : key_seen) {
    flag.store(0, std::memory_order_relaxed);
  }

  // Deterministic preload phase for mixed/read/scan/negative workloads so 100%
  // of preloaded data rests on disk in SSTables before timing begins.
  if (NeedsPreload(cfg.workload)) {
    WriteOptions preload_wopts;
    preload_wopts.sync_mode = SyncMode::kNone;
    for (uint64_t i = 0; i < cfg.num_keys; ++i) {
      const std::string key = FormatKey('0', i);
      const std::string val = MakeValue(cfg.value_size, cfg.seed ^ i);
      s = db->Put(preload_wopts, key, val);
      if (!s.ok()) {
        Die("preload Put failed", s.ToString());
      }
      key_seen[i].store(1, std::memory_order_relaxed);
    }
    s = db->Flush();
    if (!s.ok()) {
      Die("preload Flush failed", s.ToString());
    }
    s = db->WaitForBackgroundWork();
    if (!s.ok()) {
      Die("preload WaitForBackgroundWork failed", s.ToString());
    }
  }

  const EngineStats before = db->GetStats();
  const uint64_t total_ops =
      (cfg.workload == "load_seq") ? cfg.num_keys : cfg.ops;
  const bool use_zipf = (cfg.dist == "zipfian");
  const ZipfianGenerator zipf(cfg.num_keys, cfg.zipf_theta);

  std::vector<std::vector<uint64_t>> thread_latencies(
      static_cast<size_t>(cfg.threads));
  std::vector<std::thread> workers;
  workers.reserve(static_cast<size_t>(cfg.threads));

  const auto start_wall = std::chrono::steady_clock::now();
  std::atomic<bool> worker_failed{false};

  for (int tid = 0; tid < cfg.threads; ++tid) {
    const uint64_t ops_per_thread = total_ops / static_cast<uint64_t>(cfg.threads);
    const uint64_t extra =
        (static_cast<uint64_t>(tid) < total_ops % static_cast<uint64_t>(cfg.threads))
            ? 1u
            : 0u;
    const uint64_t my_ops = ops_per_thread + extra;
    const uint64_t seq_start =
        static_cast<uint64_t>(tid) * ops_per_thread +
        std::min<uint64_t>(static_cast<uint64_t>(tid),
                           total_ops % static_cast<uint64_t>(cfg.threads));

    workers.emplace_back([&, tid, my_ops, seq_start]() {
      auto& lats = thread_latencies[static_cast<size_t>(tid)];
      lats.reserve(static_cast<size_t>(my_ops));

      std::mt19937_64 rng(cfg.seed ^ (0x9E3779B97F4A7C15ULL *
                                      static_cast<uint64_t>(tid + 1)));
      std::uniform_int_distribution<uint64_t> key_dist(0, cfg.num_keys - 1);
      std::uniform_int_distribution<int> pct_dist(0, 99);

      WriteOptions wopts;
      wopts.sync_mode = cfg.sync_mode;
      ReadOptions ropts;
      std::string out_val;

      auto pick_key_id = [&]() -> uint64_t {
        return use_zipf ? zipf.Next(&rng) : key_dist(rng);
      };

      for (uint64_t i = 0; i < my_ops; ++i) {
        if (worker_failed.load(std::memory_order_acquire)) {
          return;
        }
        const auto t0 = std::chrono::steady_clock::now();
        Status op_s;

        if (cfg.workload == "load_seq") {
          const uint64_t id = seq_start + i;
          const std::string key = FormatKey('0', id);
          const std::string val = MakeValue(cfg.value_size, cfg.seed ^ id);
          op_s = db->Put(wopts, key, val);
          key_seen[id].store(1, std::memory_order_relaxed);
        } else if (cfg.workload == "load_rand") {
          const uint64_t id = pick_key_id();
          const std::string key = FormatKey('0', id);
          const std::string val = MakeValue(cfg.value_size, rng());
          op_s = db->Put(wopts, key, val);
          key_seen[id].store(1, std::memory_order_relaxed);
        } else if (cfg.workload == "write_heavy") {
          const uint64_t id = pick_key_id();
          const std::string key = FormatKey('0', id);
          if (pct_dist(rng) < 80) {
            op_s = db->Put(wopts, key, MakeValue(cfg.value_size, rng()));
          } else {
            op_s = db->Get(ropts, key, &out_val);
            if (op_s.IsNotFound()) op_s = Status::Ok();
          }
        } else if (cfg.workload == "balanced") {
          const uint64_t id = pick_key_id();
          const std::string key = FormatKey('0', id);
          if (pct_dist(rng) < 50) {
            op_s = db->Put(wopts, key, MakeValue(cfg.value_size, rng()));
          } else {
            op_s = db->Get(ropts, key, &out_val);
            if (op_s.IsNotFound()) op_s = Status::Ok();
          }
        } else if (cfg.workload == "read_heavy") {
          const uint64_t id = pick_key_id();
          const std::string key = FormatKey('0', id);
          if (pct_dist(rng) < 5) {
            op_s = db->Put(wopts, key, MakeValue(cfg.value_size, rng()));
          } else {
            op_s = db->Get(ropts, key, &out_val);
            if (op_s.IsNotFound()) op_s = Status::Ok();
          }
        } else if (cfg.workload == "scan_heavy") {
          const uint64_t id = pick_key_id();
          const std::string key = FormatKey('0', id);
          if (pct_dist(rng) < 5) {
            op_s = db->Put(wopts, key, MakeValue(cfg.value_size, rng()));
          } else {
            auto it = db->NewIterator(ropts);
            int count = 0;
            for (it->Seek(key); it->Valid() && count < 50; it->Next()) {
              ++count;
            }
            op_s = it->status();
          }
        } else {
          // negative_lookup: disjoint suffix '1' interleaves strictly inside
          // the live [min_user_key, max_user_key] range ('0') so SSTable Bloom
          // filters are exercised on every covering level (not bypassed by bounds).
          const uint64_t id = pick_key_id();
          const std::string key = FormatKey('1', id);
          op_s = db->Get(ropts, key, &out_val);
          if (op_s.IsNotFound()) {
            op_s = Status::Ok();
          } else if (op_s.ok()) {
            op_s = Status::Corruption("negative lookup unexpectedly found key");
          }
        }

        const auto t1 = std::chrono::steady_clock::now();
        if (!op_s.ok()) {
          std::fprintf(stderr, "worker %d op failed: %s\n", tid,
                       op_s.ToString().c_str());
          worker_failed.store(true, std::memory_order_release);
          return;
        }
        lats.push_back(static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0)
                .count()));
      }
    });
  }

  for (auto& th : workers) {
    th.join();
  }
  const auto end_wall = std::chrono::steady_clock::now();

  if (worker_failed.load(std::memory_order_acquire)) {
    Die("one or more benchmark workers failed");
  }

  const double elapsed_sec =
      std::chrono::duration<double>(end_wall - start_wall).count();
  const double ops_per_sec =
      elapsed_sec > 0.0 ? static_cast<double>(total_ops) / elapsed_sec : 0.0;

  // Flush remaining MemTable entries and wait for background compaction so
  // WA/SA and final level distribution reflect durable on-disk state.
  if (cfg.workload != "negative_lookup") {
    s = db->Flush();
    if (!s.ok()) {
      Die("post-run Flush failed", s.ToString());
    }
    s = db->WaitForBackgroundWork();
    if (!s.ok()) {
      Die("post-run WaitForBackgroundWork failed", s.ToString());
    }
  }

  const EngineStats after = db->GetStats();

  const uint64_t delta_user = after.user_bytes_written - before.user_bytes_written;
  const uint64_t delta_wal = after.wal_bytes_written - before.wal_bytes_written;
  const uint64_t delta_flush =
      after.flush_bytes_written - before.flush_bytes_written;
  const uint64_t delta_compact_read =
      after.compaction_bytes_read - before.compaction_bytes_read;
  const uint64_t delta_compact_write =
      after.compaction_bytes_written - before.compaction_bytes_written;
  const uint64_t delta_bloom_checks = after.bloom_checks - before.bloom_checks;
  const uint64_t delta_bloom_neg = after.bloom_negatives - before.bloom_negatives;
  const uint64_t delta_block_reads =
      after.data_block_reads - before.data_block_reads;
  const uint64_t delta_flushes = after.flush_count - before.flush_count;
  const uint64_t delta_compactions =
      after.compaction_count - before.compaction_count;

  uint64_t live_keys = 0;
  for (const auto& flag : key_seen) {
    live_keys += flag.load(std::memory_order_relaxed);
  }
  const uint64_t live_kv_bytes =
      live_keys * static_cast<uint64_t>(kKeyLen + cfg.value_size);

  const double total_wa =
      delta_user > 0
          ? static_cast<double>(delta_wal + delta_flush + delta_compact_write) /
                static_cast<double>(delta_user)
          : 0.0;
  const double sst_wa =
      delta_user > 0
          ? static_cast<double>(delta_flush + delta_compact_write) /
                static_cast<double>(delta_user)
          : 0.0;
  const double sa =
      live_kv_bytes > 0
          ? static_cast<double>(after.on_disk_sst_bytes) /
                static_cast<double>(live_kv_bytes)
          : 0.0;
  const double dir_sa =
      live_kv_bytes > 0
          ? static_cast<double>(after.total_dir_bytes) /
                static_cast<double>(live_kv_bytes)
          : 0.0;
  const double bloom_skip_pct =
      delta_bloom_checks > 0
          ? 100.0 * static_cast<double>(delta_bloom_neg) /
                static_cast<double>(delta_bloom_checks)
          : 0.0;
  const double block_reads_per_op =
      total_ops > 0
          ? static_cast<double>(delta_block_reads) /
                static_cast<double>(total_ops)
          : 0.0;

  uint32_t max_level = 0;
  for (const auto& ls : after.levels) {
    if (ls.file_count > 0 && ls.level > max_level) {
      max_level = ls.level;
    }
  }

  std::vector<uint64_t> all_lat;
  all_lat.reserve(static_cast<size_t>(total_ops));
  for (const auto& v : thread_latencies) {
    all_lat.insert(all_lat.end(), v.begin(), v.end());
  }
  std::sort(all_lat.begin(), all_lat.end());

  const double p50_us = Percentile(all_lat, 50.0);
  const double p95_us = Percentile(all_lat, 95.0);
  const double p99_us = Percentile(all_lat, 99.0);
  const double p999_us = Percentile(all_lat, 99.9);

  std::printf(
      "[%s] workload=%s dist=%s sync=%s threads=%d keys=%llu ops=%llu "
      "bloom=%zu l0_trig=%zu\n"
      "  throughput: %.1f ops/sec (%.3f s) | lat_us: p50=%.2f p95=%.2f "
      "p99=%.2f p999=%.2f\n"
      "  WA: total=%.3f sst=%.3f | SA: sst=%.3f dir=%.3f | levels: max=L%u "
      "flushes=%llu compactions=%llu\n"
      "  I/O: bloom_checks=%llu bloom_neg=%llu (skip=%.2f%%) "
      "data_block_reads=%llu (%.4f/op)\n",
      cfg.label.c_str(), cfg.workload.c_str(), cfg.dist.c_str(),
      cfg.sync_mode_str.c_str(), cfg.threads,
      static_cast<unsigned long long>(cfg.num_keys),
      static_cast<unsigned long long>(total_ops), cfg.bloom_bits,
      cfg.l0_trigger, ops_per_sec, elapsed_sec, p50_us, p95_us, p99_us,
      p999_us, total_wa, sst_wa, sa, dir_sa, max_level,
      static_cast<unsigned long long>(delta_flushes),
      static_cast<unsigned long long>(delta_compactions),
      static_cast<unsigned long long>(delta_bloom_checks),
      static_cast<unsigned long long>(delta_bloom_neg), bloom_skip_pct,
      static_cast<unsigned long long>(delta_block_reads), block_reads_per_op);
  std::fflush(stdout);

  if (!cfg.csv_path.empty()) {
    std::error_code ec;
    const bool need_header = !std::filesystem::exists(cfg.csv_path, ec) ||
                             std::filesystem::file_size(cfg.csv_path, ec) == 0;
    if (cfg.csv_path.has_parent_path()) {
      std::filesystem::create_directories(cfg.csv_path.parent_path(), ec);
    }
    std::ofstream out(cfg.csv_path, std::ios::out | std::ios::app);
    if (!out.is_open()) {
      Die("failed to open csv path", cfg.csv_path.string());
    }
    if (need_header) {
      out << "label,workload,dist,sync_mode,threads,num_keys,ops,value_size,"
             "memtable_kb,l0_trigger,bloom_bits,ops_per_sec,p50_us,p95_us,"
             "p99_us,p999_us,total_wa,sst_wa,sa,dir_sa,bloom_checks,"
             "bloom_negatives,bloom_skip_pct,data_block_reads,"
             "block_reads_per_op,max_level,num_flushes,num_compactions,"
             "elapsed_sec,user_bytes,wal_bytes,flush_bytes,compact_read_bytes,"
             "compact_write_bytes,sst_bytes,dir_bytes,live_kv_bytes\n";
    }
    char row[1024];
    std::snprintf(
        row, sizeof(row),
        "%s,%s,%s,%s,%d,%llu,%llu,%zu,%zu,%zu,%zu,%.2f,%.2f,%.2f,%.2f,%.2f,"
        "%.4f,%.4f,%.4f,%.4f,%llu,%llu,%.2f,%llu,%.4f,%u,%llu,%llu,%.3f,"
        "%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu\n",
        cfg.label.c_str(), cfg.workload.c_str(), cfg.dist.c_str(),
        cfg.sync_mode_str.c_str(), cfg.threads,
        static_cast<unsigned long long>(cfg.num_keys),
        static_cast<unsigned long long>(total_ops), cfg.value_size,
        cfg.memtable_kb, cfg.l0_trigger, cfg.bloom_bits, ops_per_sec, p50_us,
        p95_us, p99_us, p999_us, total_wa, sst_wa, sa, dir_sa,
        static_cast<unsigned long long>(delta_bloom_checks),
        static_cast<unsigned long long>(delta_bloom_neg), bloom_skip_pct,
        static_cast<unsigned long long>(delta_block_reads), block_reads_per_op,
        max_level, static_cast<unsigned long long>(delta_flushes),
        static_cast<unsigned long long>(delta_compactions), elapsed_sec,
        static_cast<unsigned long long>(delta_user),
        static_cast<unsigned long long>(delta_wal),
        static_cast<unsigned long long>(delta_flush),
        static_cast<unsigned long long>(delta_compact_read),
        static_cast<unsigned long long>(delta_compact_write),
        static_cast<unsigned long long>(after.on_disk_sst_bytes),
        static_cast<unsigned long long>(after.total_dir_bytes),
        static_cast<unsigned long long>(live_kv_bytes));
    out << row;
    out.flush();
    if (!out.good()) {
      Die("failed writing csv row", cfg.csv_path.string());
    }
  }

  db.reset();
  if (cfg.temp_db) {
    std::error_code ec;
    std::filesystem::remove_all(cfg.db_dir, ec);
  }
  return 0;
}

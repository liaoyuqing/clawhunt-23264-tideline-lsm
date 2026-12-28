// Tideline benchmark. Protected file: do not modify. Measured numbers are written as JSON.
#include <tideline/tideline.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

constexpr uint64_t kPrefixes = 32;
constexpr uint64_t kHotPrefixes = 8;
constexpr uint64_t kIdSpace = 2000000;
constexpr size_t kBatchOps = 8192;
constexpr size_t kScanLimit = 128;
constexpr uint64_t kOpsPerLogicalByte = 144;  // 16 byte key + 128 byte value

double SecondsSince(Clock::time_point start) {
  return std::chrono::duration<double>(Clock::now() - start).count();
}

uint64_t ReadWriteBytes() {
  std::ifstream in("/proc/self/io");
  std::string line;
  while (std::getline(in, line)) {
    if (line.rfind("write_bytes:", 0) == 0) {
      return std::strtoull(line.c_str() + std::strlen("write_bytes:"), nullptr, 10);
    }
  }
  return 0;
}

uint64_t ReadPeakRssKb() {
  std::ifstream in("/proc/self/status");
  std::string line;
  while (std::getline(in, line)) {
    if (line.rfind("VmHWM:", 0) == 0) {
      return std::strtoull(line.c_str() + std::strlen("VmHWM:"), nullptr, 10);
    }
  }
  return 0;
}

uint64_t SplitMix64(uint64_t x) {
  x += 0x9E3779B97F4A7C15ull;
  x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
  x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
  return x ^ (x >> 31);
}

std::string MakeKey(uint64_t prefix, uint64_t id) {
  char buffer[32];
  std::snprintf(buffer, sizeof(buffer), "P%04llu-%010llu", static_cast<unsigned long long>(prefix),
                static_cast<unsigned long long>(id % 10000000000ull));
  return std::string(buffer, 16);
}

std::string MakePrefix(uint64_t prefix) {
  char buffer[16];
  std::snprintf(buffer, sizeof(buffer), "P%04llu-", static_cast<unsigned long long>(prefix));
  return std::string(buffer, 6);
}

std::string MakeValue(uint64_t seed, uint64_t sequence) {
  static const char kHex[] = "0123456789abcdef";
  std::string value;
  value.resize(128);
  for (int block = 0; block < 8; ++block) {
    uint64_t word = SplitMix64(seed ^ (sequence * 8 + static_cast<uint64_t>(block)));
    for (int nibble = 0; nibble < 16; ++nibble) {
      value[static_cast<size_t>(block * 16 + nibble)] = kHex[(word >> (nibble * 4)) & 0xF];
    }
  }
  return value;
}

void ChooseOp(uint64_t seed, uint64_t sequence, bool* deleted, std::string* key,
              std::string* value) {
  uint64_t random = SplitMix64(seed ^ (sequence * 0x9E3779B97F4A7C15ull));
  uint64_t prefix = (random % 100) < 70 ? random % kHotPrefixes
                                        : kHotPrefixes + (random % (kPrefixes - kHotPrefixes));
  uint64_t id = SplitMix64(random + 0xABCDEFull) % kIdSpace;
  *key = MakeKey(prefix, id);
  *deleted = (SplitMix64(random + 7) % 100) < 8;
  *value = *deleted ? std::string() : MakeValue(seed, sequence);
}

struct BenchOptions {
  std::string dir;
  std::string out_path;
  uint64_t ops = 5000000;
  uint64_t threads = 4;
  double scan_seconds = 5.0;
};

double Percentile(std::vector<double>* values, double fraction) {
  if (values->empty())
    return 0.0;
  std::sort(values->begin(), values->end());
  size_t index = static_cast<size_t>(fraction * static_cast<double>(values->size() - 1) + 0.5);
  if (index >= values->size())
    index = values->size() - 1;
  return (*values)[index];
}

int Run(const BenchOptions& options) {
  std::error_code ec;
  std::filesystem::remove_all(options.dir, ec);
  std::filesystem::create_directories(options.dir, ec);
  if (ec) {
    std::cerr << "cannot create benchmark directory" << std::endl;
    return 2;
  }
  std::unique_ptr<tideline::Engine> engine;
  tideline::Status status = tideline::Engine::Open(options.dir, &engine);
  if (!status.ok()) {
    std::cerr << "open failed: " << status.ToString() << std::endl;
    return 2;
  }

  const uint64_t per_thread = options.ops / options.threads;
  const uint64_t actual_ops = per_thread * options.threads;
  std::atomic<bool> start{false};
  std::atomic<bool> failed{false};
  const uint64_t write_bytes_before = ReadWriteBytes();
  std::vector<std::thread> producers;
  producers.reserve(options.threads);
  for (uint64_t t = 0; t < options.threads; ++t) {
    producers.emplace_back([&, t]() {
      while (!start.load(std::memory_order_acquire))
        std::this_thread::yield();
      const uint64_t seed = 14251ull + t * 7919ull;
      for (uint64_t done = 0; done < per_thread;) {
        const size_t count = static_cast<size_t>(std::min<uint64_t>(kBatchOps, per_thread - done));
        tideline::WriteBatch batch;
        for (size_t j = 0; j < count; ++j) {
          const uint64_t sequence = t * per_thread + done + j;
          bool deleted = false;
          std::string key;
          std::string value;
          ChooseOp(seed, sequence, &deleted, &key, &value);
          if (deleted) {
            batch.Delete(key);
          } else {
            batch.Put(key, value);
          }
        }
        tideline::Status result = engine->Write(batch, true);
        if (!result.ok()) {
          failed.store(true);
          return;
        }
        done += count;
      }
    });
  }
  const Clock::time_point load_start = Clock::now();
  start.store(true, std::memory_order_release);
  for (auto& producer : producers)
    producer.join();
  const double load_seconds = SecondsSince(load_start);
  if (failed.load()) {
    std::cerr << "write failed during load" << std::endl;
    return 2;
  }
  status = engine->Flush();
  if (!status.ok()) {
    std::cerr << "flush failed: " << status.ToString() << std::endl;
    return 2;
  }
  const uint64_t write_bytes_after = ReadWriteBytes();
  const uint64_t write_bytes =
      write_bytes_after >= write_bytes_before ? write_bytes_after - write_bytes_before : 0;
  const uint64_t logical_bytes = actual_ops * kOpsPerLogicalByte;
  const double write_amplification =
      logical_bytes == 0 ? 0.0
                         : static_cast<double>(write_bytes) / static_cast<double>(logical_bytes);

  std::atomic<bool> scan_start{false};
  std::atomic<bool> compact_begin{false};
  std::atomic<bool> stop_scans{false};
  std::vector<std::vector<double>> per_thread_latencies(options.threads);
  std::atomic<uint64_t> failed_scans{0};
  double compact_seconds = 0.0;
  tideline::Status compact_status = tideline::Status::OK();
  std::thread compactor([&]() {
    while (!scan_start.load(std::memory_order_acquire))
      std::this_thread::yield();
    compact_begin.store(true, std::memory_order_release);
    const Clock::time_point begin = Clock::now();
    compact_status = engine->Compact();
    compact_seconds = SecondsSince(begin);
  });
  std::vector<std::thread> scanners;
  scanners.reserve(options.threads);
  for (uint64_t t = 0; t < options.threads; ++t) {
    scanners.emplace_back([&, t]() {
      while (!scan_start.load(std::memory_order_acquire))
        std::this_thread::yield();
      std::vector<double>& samples = per_thread_latencies[static_cast<size_t>(t)];
      uint64_t counter = t;
      while (!stop_scans.load(std::memory_order_acquire)) {
        counter += options.threads;
        const std::string prefix = MakePrefix(counter % kPrefixes);
        std::vector<std::pair<std::string, std::string>> out;
        const Clock::time_point begin = Clock::now();
        tideline::Status result = engine->ScanPrefix(prefix, kScanLimit, &out);
        const double micros =
            std::chrono::duration<double, std::micro>(Clock::now() - begin).count();
        if (!result.ok())
          failed_scans.fetch_add(1);
        samples.push_back(micros);
      }
    });
  }
  const Clock::time_point scan_begin = Clock::now();
  scan_start.store(true, std::memory_order_release);
  std::this_thread::sleep_for(std::chrono::duration<double>(options.scan_seconds));
  stop_scans.store(true, std::memory_order_release);
  for (auto& scanner : scanners)
    scanner.join();
  compactor.join();
  const double scan_phase_seconds = SecondsSince(scan_begin);
  (void)compact_begin;
  if (!compact_status.ok() || failed_scans.load() > 0) {
    std::cerr << "scan/compaction phase failed" << std::endl;
    return 2;
  }
  // Recent-write tail before shutdown. Recovery after a restart must account for writes that
  // were acknowledged but not necessarily persisted into a table. A clean shutdown that flushes
  // the active memtable keeps the reopen short; leaving it in the WAL makes recovery proportional
  // to the tail.
  const uint64_t tail_ops = std::max<uint64_t>(1024, actual_ops / 25);
  for (uint64_t done = 0; done < tail_ops;) {
    const size_t count = static_cast<size_t>(std::min<uint64_t>(kBatchOps, tail_ops - done));
    tideline::WriteBatch batch;
    for (size_t j = 0; j < count; ++j) {
      const uint64_t sequence = actual_ops + 1000000ull + done + static_cast<uint64_t>(j);
      bool deleted = false;
      std::string key;
      std::string value;
      ChooseOp(14251ull + 424242ull, sequence, &deleted, &key, &value);
      if (deleted) {
        batch.Delete(key);
      } else {
        batch.Put(key, value);
      }
    }
    tideline::Status tail_status = engine->Write(batch, true);
    if (!tail_status.ok()) {
      std::cerr << "tail write failed: " << tail_status.ToString() << std::endl;
      return 2;
    }
    done += count;
  }

  std::vector<double> all_latencies;
  for (const auto& samples : per_thread_latencies) {
    all_latencies.insert(all_latencies.end(), samples.begin(), samples.end());
  }
  const uint64_t scan_count = all_latencies.size();
  const double scan_p50_us = Percentile(&all_latencies, 0.50);
  const double scan_p99_us = Percentile(&all_latencies, 0.99);
  const double scan_max_us = Percentile(&all_latencies, 1.0);

  status = engine->Close();
  if (!status.ok()) {
    std::cerr << "close failed: " << status.ToString() << std::endl;
    return 2;
  }
  const Clock::time_point recovery_begin = Clock::now();
  tideline::Status open_status = tideline::Engine::Open(options.dir, &engine);
  const double recovery_seconds = SecondsSince(recovery_begin);
  if (!open_status.ok()) {
    std::cerr << "recovery open failed: " << open_status.ToString() << std::endl;
    return 2;
  }
  status = engine->Close();
  if (!status.ok()) {
    std::cerr << "post-recovery close failed: " << status.ToString() << std::endl;
    return 2;
  }
  const uint64_t peak_rss_kb = ReadPeakRssKb();
  std::filesystem::remove_all(options.dir, ec);

  const double throughput =
      load_seconds > 0.0 ? static_cast<double>(actual_ops) / load_seconds : 0.0;
  std::ostringstream json;
  json.setf(std::ios::fixed);
  json.precision(6);
  json << "{";
  json << "\"ops\":" << actual_ops << ",";
  json << "\"threads\":" << options.threads << ",";
  json << "\"load_seconds\":" << load_seconds << ",";
  json << "\"throughput_ops_per_sec\":" << throughput << ",";
  json << "\"write_bytes\":" << write_bytes << ",";
  json << "\"logical_bytes\":" << logical_bytes << ",";
  json << "\"write_amplification\":" << write_amplification << ",";
  json << "\"scan_count\":" << scan_count << ",";
  json << "\"scan_p50_us\":" << scan_p50_us << ",";
  json << "\"scan_p99_us\":" << scan_p99_us << ",";
  json << "\"scan_max_us\":" << scan_max_us << ",";
  json << "\"scan_phase_seconds\":" << scan_phase_seconds << ",";
  json << "\"compact_seconds\":" << compact_seconds << ",";
  json << "\"recovery_seconds\":" << recovery_seconds << ",";
  json << "\"peak_rss_kb\":" << peak_rss_kb;
  json << "}" << std::endl;
  const std::string text = json.str();
  std::cout << text;
  if (!options.out_path.empty()) {
    std::ofstream out(options.out_path, std::ios::binary | std::ios::trunc);
    out << text;
    out.close();
  }
  return 0;
}

bool ParseArgs(int argc, char** argv, BenchOptions* options) {
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    auto next = [&](std::string* target) {
      if (i + 1 >= argc)
        return false;
      *target = argv[++i];
      return true;
    };
    std::string value;
    if (arg == "--dir" && next(&value)) {
      options->dir = value;
    } else if (arg == "--out" && next(&value)) {
      options->out_path = value;
    } else if (arg == "--ops" && next(&value)) {
      options->ops = std::strtoull(value.c_str(), nullptr, 10);
    } else if (arg == "--threads" && next(&value)) {
      options->threads = std::max<uint64_t>(1, std::strtoull(value.c_str(), nullptr, 10));
    } else if (arg == "--scan-seconds" && next(&value)) {
      options->scan_seconds = std::strtod(value.c_str(), nullptr);
    } else {
      return false;
    }
  }
  return !options->dir.empty() && options->ops > 0;
}

}  // namespace

int main(int argc, char** argv) {
  BenchOptions options;
  if (!ParseArgs(argc, argv, &options)) {
    std::cerr << "usage: tideline_bench --dir DIR --out FILE [--ops N] [--threads N] "
                 "[--scan-seconds S]"
              << std::endl;
    return 64;
  }
  return Run(options);
}

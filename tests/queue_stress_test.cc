// Hidden stress test: concurrent sync batches, bounded memory, and a snapshot that must stay
// stable while writers, a flush and a compaction replace the live tables.
#include <tideline/tideline.h>

#include <sys/resource.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

namespace tide = tideline;
constexpr int kThreads = 8;
constexpr int kBatches = 120;
constexpr int kPerBatch = 64;

std::string KeyFor(int thread, int index) {
  char buffer[32];
  std::snprintf(buffer, sizeof(buffer), "q%02d-%05d", thread, index);
  return buffer;
}

std::string ValueFor(int thread, int index) {
  return std::string(48, static_cast<char>('a' + ((thread + index) % 26)));
}

}  // namespace

int main(int argc, char** argv) {
  const std::string dir = argc > 1 ? argv[1] : "/tmp/tideline-queue-stress";
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  std::unique_ptr<tide::Engine> engine;
  tide::Status status = tide::Engine::Open(dir, &engine);
  if (!status.ok() || !engine) {
    std::fprintf(stderr, "QUEUE_STRESS_FAIL open\n");
    return 1;
  }

  // Seed data, flush it into a table, then snapshot that state.
  std::vector<std::pair<std::string, std::string>> expected;
  for (int i = 0; i < 200; ++i) {
    char key[32];
    std::snprintf(key, sizeof(key), "s%04d", i);
    const std::string value = "seed-value-" + std::to_string(i);
    if (!engine->Put(key, value, (i % 50) == 0).ok()) {
      std::fprintf(stderr, "QUEUE_STRESS_FAIL seed\n");
      return 1;
    }
    expected.emplace_back(key, value);
  }
  if (!engine->Flush().ok()) {
    std::fprintf(stderr, "QUEUE_STRESS_FAIL seed_flush\n");
    return 1;
  }
  std::unique_ptr<tide::Snapshot> snapshot = engine->CreateSnapshot();
  if (!snapshot) {
    std::fprintf(stderr, "QUEUE_STRESS_FAIL snapshot\n");
    return 1;
  }
  std::atomic<bool> stop_readers{false};
  std::atomic<int> snapshot_failures{0};
  std::vector<std::thread> readers;
  for (int r = 0; r < 2; ++r) {
    readers.emplace_back([&]() {
      while (!stop_readers.load(std::memory_order_acquire)) {
        std::vector<std::pair<std::string, std::string>> actual;
        tide::Status scan = snapshot->ScanPrefix("s", 1000, &actual);
        if (!scan.ok() || actual != expected) {
          snapshot_failures.fetch_add(1);
        }
        std::string value;
        bool found = false;
        tide::Status get = snapshot->Get("s0007", &value, &found);
        if (!get.ok() || !found || value != expected[7].second) {
          snapshot_failures.fetch_add(1);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
    });
  }

  std::atomic<bool> start{false};
  std::atomic<int> write_failures{0};
  std::vector<std::thread> threads;
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&, t]() {
      while (!start.load(std::memory_order_acquire))
        std::this_thread::yield();
      for (int b = 0; b < kBatches; ++b) {
        tide::WriteBatch batch;
        for (int j = 0; j < kPerBatch; ++j) {
          const int index = b * kPerBatch + j;
          batch.Put(KeyFor(t, index), ValueFor(t, index));
        }
        if (!engine->Write(batch, (b % 16) == 0).ok()) {
          write_failures.fetch_add(1);
          return;
        }
        if (b == 30 || b == 70) {
          if (!engine->Flush().ok()) {
            write_failures.fetch_add(1);
            return;
          }
        }
      }
    });
  }
  start.store(true, std::memory_order_release);
  std::this_thread::sleep_for(std::chrono::milliseconds(5));
  if (!engine->Compact().ok()) {
    std::fprintf(stderr, "QUEUE_STRESS_FAIL compact\n");
    return 1;
  }
  for (auto& thread : threads)
    thread.join();
  stop_readers.store(true, std::memory_order_release);
  for (auto& reader : readers)
    reader.join();
  if (snapshot_failures.load() != 0) {
    std::fprintf(stderr, "QUEUE_STRESS_FAIL snapshot_changed=%d\n", snapshot_failures.load());
    return 1;
  }
  {
    std::vector<std::pair<std::string, std::string>> actual;
    tide::Status scan = snapshot->ScanPrefix("s", 1000, &actual);
    if (!scan.ok() || actual != expected) {
      std::fprintf(stderr, "QUEUE_STRESS_FAIL final_snapshot_scan\n");
      return 1;
    }
  }
  std::printf("SNAPSHOT_CONCURRENT_OK readers=2 snapshots_ok=1\n");
  if (write_failures.load() != 0) {
    std::fprintf(stderr, "QUEUE_STRESS_FAIL writes=%d\n", write_failures.load());
    return 1;
  }
  int missing = 0;
  int wrong = 0;
  for (int t = 0; t < kThreads; ++t) {
    for (int index = 0; index < kBatches * kPerBatch; ++index) {
      std::string value;
      bool found = false;
      status = engine->Get(KeyFor(t, index), &value, &found);
      if (!status.ok() || !found) {
        ++missing;
      } else if (value != ValueFor(t, index)) {
        ++wrong;
      }
    }
  }
  struct rusage usage {};
  getrusage(RUSAGE_SELF, &usage);
  const long peak_kb = usage.ru_maxrss;
  if (missing != 0 || wrong != 0) {
    std::fprintf(stderr, "QUEUE_STRESS_FAIL missing=%d wrong=%d\n", missing, wrong);
    return 1;
  }
  if (!engine->Close().ok())
    return 1;
  std::printf("QUEUE_STRESS_OK threads=%d batches=%d ops=%d peak_rss_kb=%ld\n", kThreads,
              kThreads * kBatches, kThreads * kBatches * kPerBatch, peak_kb);
  if (peak_kb > 2000000) {
    std::fprintf(stderr, "QUEUE_STRESS_FAIL peak_rss_kb=%ld\n", peak_kb);
    return 1;
  }
  return 0;
}

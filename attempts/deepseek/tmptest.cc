#include <tideline/tideline.h>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using tideline::Engine;
using tideline::Snapshot;
using tideline::Status;
using tideline::StatusCode;
using tideline::WriteBatch;

static int failures = 0;
static int g_step = -1;

static std::string Hex(const std::string& s) {
  static const char* digits = "0123456789abcdef";
  std::string out;
  for (unsigned char c : s) {
    out.push_back(digits[c >> 4]);
    out.push_back(digits[c & 15]);
  }
  return out;
}
#define CHECK(x)                                                      \
  do {                                                                \
    if (!(x)) {                                                       \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); \
      ++failures;                                                     \
    }                                                                 \
  } while (0)

static bool HasPrefix(const std::string& key, const std::string& prefix) {
  return key.size() >= prefix.size() && key.compare(0, prefix.size(), prefix) == 0;
}

static std::string RandValue(std::mt19937_64* rng) {
  const size_t len = static_cast<size_t>((*rng)() % 41);
  std::string value;
  value.resize(len);
  for (char& c : value) c = static_cast<char>((*rng)() % 256);
  return value;
}

static void CheckScan(const Engine* engine, const Snapshot* snapshot, const std::string& prefix,
                      size_t limit, const std::map<std::string, std::string>& oracle) {
  std::vector<std::pair<std::string, std::string>> out;
  Status status = snapshot ? snapshot->ScanPrefix(prefix, limit, &out)
                           : engine->ScanPrefix(prefix, limit, &out);
  CHECK(status.ok());
  std::vector<std::pair<std::string, std::string>> expected;
  if (limit > 0) {
    for (auto it = oracle.lower_bound(prefix); it != oracle.end(); ++it) {
      if (!HasPrefix(it->first, prefix)) break;
      expected.emplace_back(it->first, it->second);
      if (expected.size() >= limit) break;
    }
  }
  if (out != expected) {
    std::fprintf(stderr,
                 "scan mismatch step=%d snap=%d prefix=%s limit=%zu got=%zu want=%zu\n",
                 g_step, snapshot ? 1 : 0, Hex(prefix).c_str(), limit, out.size(),
                 expected.size());
    for (size_t i = 0; i < out.size() && i < 8; ++i) {
      std::fprintf(stderr, "  got  %s = %s\n", Hex(out[i].first).c_str(),
                   Hex(out[i].second).c_str());
    }
    for (size_t i = 0; i < expected.size() && i < 8; ++i) {
      std::fprintf(stderr, "  want %s = %s\n", Hex(expected[i].first).c_str(),
                   Hex(expected[i].second).c_str());
    }
    ++failures;
    std::exit(1);
  }
}

static void CheckGet(const Engine* engine, const Snapshot* snapshot, const std::string& key,
                     const std::map<std::string, std::string>& oracle) {
  std::string value = "sentinel";
  bool found = true;
  Status status = snapshot ? snapshot->Get(key, &value, &found) : engine->Get(key, &value, &found);
  CHECK(status.ok());
  auto it = oracle.find(key);
  if (it == oracle.end()) {
    CHECK(!found);
  } else {
    CHECK(found && value == it->second);
  }
}

static std::vector<std::string> MakeKeys() {
  const std::vector<std::string> prefixes = {"", "A", "B", std::string("\0", 1),
                                            std::string("\xff", 1), "ab"};
  const std::vector<std::string> suffixes = {std::string("a"), std::string("b"),
                                            std::string("\0", 1), std::string("\xff", 1)};
  std::vector<std::string> keys;
  for (const std::string& p : prefixes) {
    for (const std::string& s : suffixes) {
      for (const std::string& t : suffixes) keys.push_back(p + s + t);
    }
  }
  return keys;
}

static std::vector<std::string> MakePrefixes() {
  return {"", "A", "B", std::string("\0", 1), std::string("\xff", 1), "ab", "A\xff",
          std::string("\xff\xff", 2), "zzz"};
}

static void VerifyAll(const Engine* engine, const Snapshot* snapshot,
                      const std::map<std::string, std::string>& oracle,
                      const std::vector<std::string>& keys) {
  for (const std::string& key : keys) CheckGet(engine, snapshot, key, oracle);
  for (const std::string& prefix : MakePrefixes()) {
    for (size_t limit : {size_t(0), size_t(1), size_t(7), size_t(100000)}) {
      CheckScan(engine, snapshot, prefix, limit, oracle);
    }
  }
}

static void RandomTest(const std::string& dir) {
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  const std::vector<std::string> keys = MakeKeys();
  const std::vector<std::string> prefixes = MakePrefixes();
  std::mt19937_64 rng(1234567);
  std::map<std::string, std::string> oracle;
  std::unique_ptr<Engine> engine;
  CHECK(Engine::Open(dir, &engine).ok());
  struct Snap {
    std::unique_ptr<Snapshot> snap;
    std::map<std::string, std::string> oracle;
  };
  std::vector<Snap> snaps;
  for (int step = 0; step < 3000; ++step) {
    g_step = step;
    WriteBatch batch;
    const size_t count = 1 + static_cast<size_t>(rng() % 12);
    for (size_t i = 0; i < count; ++i) {
      const std::string& key = keys[static_cast<size_t>(rng() % keys.size())];
      if ((rng() % 100) < 10) {
        batch.Delete(key);
        oracle.erase(key);
      } else {
        const std::string value = RandValue(&rng);
        batch.Put(key, value);
        oracle[key] = value;
      }
    }
    const bool sync = (rng() % 8) == 0;
    CHECK(engine->Write(batch, sync).ok());
    if ((step % 17) == 0) {
      const std::string& key = keys[static_cast<size_t>(rng() % keys.size())];
      CheckGet(engine.get(), nullptr, key, oracle);
    }
    if ((step % 23) == 0) {
      const std::string& prefix = prefixes[static_cast<size_t>(rng() % prefixes.size())];
      CheckScan(engine.get(), nullptr, prefix, 1 + static_cast<size_t>(rng() % 40), oracle);
    }
    if ((step % 101) == 0) {
      snaps.push_back(Snap{engine->CreateSnapshot(), oracle});
      if (snaps.size() > 3) snaps.erase(snaps.begin());
    }
    if ((step % 97) == 0) {
      for (const Snap& s : snaps) {
        VerifyAll(engine.get(), s.snap.get(), s.oracle, keys);
      }
    }
    if ((step % 211) == 0) CHECK(engine->Flush().ok());
    if ((step % 307) == 0) CHECK(engine->Compact().ok());
    if ((step % 401) == 0) {
      CHECK(engine->Close().ok());
      engine.reset();
      CHECK(Engine::Open(dir, &engine).ok());
      VerifyAll(engine.get(), nullptr, oracle, keys);
    }
  }
  for (const Snap& s : snaps) VerifyAll(engine.get(), s.snap.get(), s.oracle, keys);
  CHECK(engine->Flush().ok());
  CHECK(engine->Compact().ok());
  VerifyAll(engine.get(), nullptr, oracle, keys);
  CHECK(engine->Close().ok());
  CHECK(engine->Close().ok());
  // Operations after close must fail.
  {
    std::string value;
    bool found = false;
    CHECK(engine->Get("Aaa", &value, &found).code() == StatusCode::kClosed);
    std::vector<std::pair<std::string, std::string>> out;
    CHECK(engine->ScanPrefix("", 5, &out).code() == StatusCode::kClosed);
    CHECK(engine->Put("x", "y", true).code() == StatusCode::kClosed);
    CHECK(engine->Flush().code() == StatusCode::kClosed);
    CHECK(engine->Compact().code() == StatusCode::kClosed);
    CHECK(engine->CreateSnapshot() == nullptr);
  }
  engine.reset();
  CHECK(Engine::Open(dir, &engine).ok());
  VerifyAll(engine.get(), nullptr, oracle, keys);
  // Error paths.
  {
    WriteBatch bad;
    bad.Put("", "v");
    CHECK(engine->Write(bad, false).code() == StatusCode::kInvalidArgument);
    CHECK(engine->Put("", "v", false).code() == StatusCode::kInvalidArgument);
    CHECK(engine->Delete("", false).code() == StatusCode::kInvalidArgument);
    std::string too_long(1025, 'k');
    CHECK(engine->Put(too_long, "v", false).code() == StatusCode::kInvalidArgument);
    CHECK(engine->Put("ok", too_long, false).ok());
    std::string value;
    bool found = false;
    CHECK(engine->Get("", &value, &found).code() == StatusCode::kInvalidArgument);
    std::vector<std::pair<std::string, std::string>> out;
    CHECK(engine->ScanPrefix("", 0, &out).ok() && out.empty());
    CHECK(engine->ScanPrefix(std::string(1025, 'p'), 1, &out).code() ==
          StatusCode::kInvalidArgument);
    CHECK(engine->ScanPrefix("", 1, nullptr).code() == StatusCode::kInvalidArgument);
    CHECK(engine->Get("ok", &value, nullptr).code() == StatusCode::kInvalidArgument);
  }
  CHECK(engine->Close().ok());
}

// Writes deterministic records then exits without Close, leaving WAL state for replay.
static void CrashTest(const std::string& dir) {
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  const pid_t pid = ::fork();
  CHECK(pid >= 0);
  if (pid == 0) {
    std::unique_ptr<Engine> engine;
    if (!Engine::Open(dir, &engine).ok()) ::_exit(2);
    for (int i = 0; i < 10; ++i) {
      WriteBatch batch;
      batch.Put("key" + std::to_string(i), "value" + std::to_string(i));
      if (!engine->Write(batch, true).ok()) ::_exit(3);
    }
    ::_exit(0);
  }
  int status = 0;
  CHECK(::waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
  // Torn tail: drop the last few bytes of the final record so that batch is discarded.
  const std::string wal = dir + "/wal.log";
  struct stat st {};
  CHECK(::stat(wal.c_str(), &st) == 0 && st.st_size > 8);
  CHECK(::truncate(wal.c_str(), st.st_size - 5) == 0);
  std::unique_ptr<Engine> engine;
  CHECK(Engine::Open(dir, &engine).ok());
  for (int i = 0; i < 9; ++i) {
    std::string value;
    bool found = false;
    CHECK(engine->Get("key" + std::to_string(i), &value, &found).ok());
    CHECK(found && value == "value" + std::to_string(i));
  }
  {
    std::string value;
    bool found = false;
    CHECK(engine->Get("key9", &value, &found).ok());
    CHECK(!found);
  }
  CHECK(engine->Put("after", "tail", true).ok());
  CHECK(engine->Close().ok());
  engine.reset();
  CHECK(Engine::Open(dir, &engine).ok());
  std::string value;
  bool found = false;
  CHECK(engine->Get("after", &value, &found).ok() && found && value == "tail");
  CHECK(engine->Close().ok());
}

static void ConcurrentTest(const std::string& dir) {
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  std::unique_ptr<Engine> engine;
  CHECK(Engine::Open(dir, &engine).ok());
  constexpr int kThreads = 4;
  constexpr int kOps = 30000;
  const std::string value(128, 'v');
  std::atomic<bool> stop{false};
  std::atomic<int> errors{0};
  std::vector<std::thread> producers;
  for (int t = 0; t < kThreads; ++t) {
    producers.emplace_back([&, t]() {
      const std::string prefix = "T" + std::to_string(t) + "-";
      for (int done = 0; done < kOps; done += 100) {
        WriteBatch batch;
        for (int j = 0; j < 100 && done + j < kOps; ++j) {
          batch.Put(prefix + std::to_string(done + j), value);
        }
        if (!engine->Write(batch, true).ok()) errors.fetch_add(1);
      }
    });
  }
  std::vector<std::thread> scanners;
  for (int t = 0; t < 2; ++t) {
    scanners.emplace_back([&, t]() {
      while (!stop.load()) {
        std::vector<std::pair<std::string, std::string>> out;
        const std::string prefix = "T" + std::to_string(t % kThreads) + "-";
        if (!engine->ScanPrefix(prefix, 128, &out).ok()) errors.fetch_add(1);
        if ((t + static_cast<int>(out.size())) % 17 == 0) {
          std::unique_ptr<Snapshot> snap = engine->CreateSnapshot();
          if (snap && !snap->ScanPrefix("", 64, &out).ok()) errors.fetch_add(1);
        }
      }
    });
  }
  for (std::thread& producer : producers) producer.join();
  stop.store(true);
  for (std::thread& scanner : scanners) scanner.join();
  CHECK(errors.load() == 0);
  CHECK(engine->Flush().ok());
  CHECK(engine->Compact().ok());
  for (int t = 0; t < kThreads; ++t) {
    const std::string prefix = "T" + std::to_string(t) + "-";
    std::vector<std::pair<std::string, std::string>> out;
    CHECK(engine->ScanPrefix(prefix, 1000000, &out).ok());
    CHECK(out.size() == static_cast<size_t>(kOps));
    std::map<std::string, std::string> expected;
    for (int j = 0; j < kOps; ++j) expected[prefix + std::to_string(j)] = value;
    CHECK(out.size() == expected.size());
    for (size_t i = 0; i < out.size(); ++i) {
      if (i > 0) CHECK(out[i - 1].first < out[i].first);
      auto it = expected.find(out[i].first);
      CHECK(it != expected.end() && it->second == out[i].second);
    }
  }
  CHECK(engine->Close().ok());
  engine.reset();
  CHECK(Engine::Open(dir, &engine).ok());
  for (int t = 0; t < kThreads; ++t) {
    const std::string prefix = "T" + std::to_string(t) + "-";
    std::vector<std::pair<std::string, std::string>> out;
    CHECK(engine->ScanPrefix(prefix, 1000000, &out).ok());
    CHECK(out.size() == static_cast<size_t>(kOps));
  }
  CHECK(engine->Close().ok());
}

int main(int argc, char** argv) {
  const std::string base = argc > 1 ? argv[1] : "/tmp/tideline-random";
  RandomTest(base + "-random");
  std::printf("random %s\n", failures == 0 ? "OK" : "FAILED");
  CrashTest(base + "-crash");
  std::printf("crash %s\n", failures == 0 ? "OK" : "FAILED");
  ConcurrentTest(base + "-conc");
  std::printf("concurrent %s\n", failures == 0 ? "OK" : "FAILED");
  if (failures != 0) {
    std::fprintf(stderr, "%d failures\n", failures);
    return 1;
  }
  std::printf("ALL OK\n");
  return 0;
}

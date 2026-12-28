// Hidden randomized differential test against an independent std::map oracle.
#include <tideline/tideline.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {

namespace tide = tideline;
using Oracle = std::map<std::string, std::string>;

uint64_t SplitMix64(uint64_t x) {
  x += 0x9E3779B97F4A7C15ull;
  x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
  x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
  return x ^ (x >> 31);
}

struct Rng {
  uint64_t state;
  uint64_t Next() {
    state += 0x9E3779B97F4A7C15ull;
    return SplitMix64(state);
  }
  uint64_t Range(uint64_t bound) {
    return Next() % bound;
  }
};

std::string MakeKey(Rng* rng, int alphabet) {
  static const char kSmall[] = {'a', 'b', 'c', 'd', 'e'};
  static const unsigned char kBinary[] = {0x00, 0x01, 0x41, 0x7f, 0x80, 0xfe, 0xff};
  const size_t length = 1 + static_cast<size_t>(rng->Range(4));
  std::string key;
  key.reserve(length);
  for (size_t i = 0; i < length; ++i) {
    if (alphabet == 0) {
      key.push_back(kSmall[rng->Range(5)]);
    } else {
      key.push_back(static_cast<char>(kBinary[rng->Range(7)]));
    }
  }
  return key;
}

std::string MakeValue(Rng* rng) {
  const size_t length = static_cast<size_t>(rng->Range(24));
  std::string value(length, '\0');
  for (size_t i = 0; i < length; ++i)
    value[i] = static_cast<char>('A' + rng->Range(26));
  return value;
}

const std::vector<std::string>& Prefixes(int alphabet) {
  static const std::vector<std::string> kSmall = {"", "a", "b", "aa", "c"};
  static const std::vector<std::string> kBinary = {"",
                                                   std::string(1, '\x00'),
                                                   std::string(1, '\xff'),
                                                   std::string("\x00\x00"),
                                                   std::string("\xff\xff"),
                                                   std::string(1, '\x7f')};
  return alphabet == 0 ? kSmall : kBinary;
}

std::vector<std::pair<std::string, std::string>> OracleScan(const Oracle& oracle,
                                                            const std::string& prefix,
                                                            size_t limit) {
  std::vector<std::pair<std::string, std::string>> out;
  if (limit == 0)
    return out;
  auto it = oracle.lower_bound(prefix);
  while (it != oracle.end() && out.size() < limit) {
    if (it->first.size() < prefix.size() || it->first.compare(0, prefix.size(), prefix) != 0) {
      break;
    }
    out.emplace_back(it->first, it->second);
    ++it;
  }
  return out;
}

int failures = 0;

void Fail(const char* where, uint64_t seed, int step, const std::string& detail) {
  std::fprintf(stderr, "ORACLE_FAIL where=%s seed=%llu step=%d detail=%s\n", where,
               static_cast<unsigned long long>(seed), step, detail.c_str());
  ++failures;
}

bool CheckGet(const tide::Engine& engine, const Oracle& oracle, const std::string& key,
              const char* where, uint64_t seed, int step) {
  std::string value;
  bool found = false;
  tide::Status status = engine.Get(key, &value, &found);
  auto it = oracle.find(key);
  const bool expected_found = it != oracle.end();
  if (!status.ok() || found != expected_found || (found && value != it->second)) {
    Fail(where, seed, step, "get mismatch for key of length " + std::to_string(key.size()));
    return false;
  }
  return true;
}

bool CheckScan(const tide::Engine& engine, const Oracle& oracle, const std::string& prefix,
               size_t limit, const char* where, uint64_t seed, int step) {
  std::vector<std::pair<std::string, std::string>> actual;
  tide::Status status = engine.ScanPrefix(prefix, limit, &actual);
  auto expected = OracleScan(oracle, prefix, limit);
  if (!status.ok()) {
    Fail(where, seed, step, "scan status " + status.ToString());
    return false;
  }
  if (actual != expected) {
    if (actual.size() > expected.size()) {
      std::fprintf(stderr, "ORDER_OR_EXTRA expected=%zu actual=%zu\n", expected.size(),
                   actual.size());
    }
    for (size_t i = 0; i < std::min(actual.size(), expected.size()); ++i) {
      if (actual[i].first != expected[i].first) {
        std::fprintf(stderr, "ORDER_MISMATCH index=%zu\n", i);
      } else if (actual[i].second != expected[i].second) {
        std::fprintf(stderr, "STALE_VALUE_OR_WRONG_VERSION index=%zu\n", i);
      }
    }
    std::fprintf(stderr, "SCAN_DIAG expected=%zu actual=%zu\n", expected.size(), actual.size());
    {
      size_t duplicates = 0;
      for (size_t i = 0; i < actual.size(); ++i) {
        for (size_t j = i + 1; j < actual.size(); ++j) {
          if (actual[i].first == actual[j].first) ++duplicates;
        }
      }
      std::fprintf(stderr, "SCAN_DIAG duplicates=%zu\n", duplicates);
      for (size_t i = 390; i < actual.size() && i < 400; ++i) {
        std::fprintf(stderr, "SCAN_ACTUAL index=%zu key=", i);
        for (unsigned char c : actual[i].first) std::fprintf(stderr, "%02x", c);
        std::fprintf(stderr, "\n");
      }
      for (size_t i = 390; i < expected.size() && i < 400; ++i) {
        std::fprintf(stderr, "SCAN_EXPECTED index=%zu key=", i);
        for (unsigned char c : expected[i].first) std::fprintf(stderr, "%02x", c);
        std::fprintf(stderr, "\n");
      }
    }
    for (const auto& [key, value] : expected) {
      if (std::find_if(actual.begin(), actual.end(),
                       [&key](const auto& item) { return item.first == key; }) == actual.end()) {
        std::fprintf(stderr, "MISSING_LIVE_KEY\n");
        break;
      }
    }
    for (const auto& [key, value] : actual) {
      (void)value;
      if (oracle.find(key) == oracle.end()) {
        std::fprintf(stderr, "TOMBSTONE_VISIBLE\n");
        break;
      }
    }
    Fail(where, seed, step,
         "scan mismatch prefix_len=" + std::to_string(prefix.size()) +
             " limit=" + std::to_string(limit));
    return false;
  }
  return true;
}

bool RunSeed(const std::string& root, uint64_t seed, int ops_per_seed, uint64_t* running_checksum,
             uint64_t* snapshots, uint64_t* tombstones) {
  const std::string dir = root + "/seed-" + std::to_string(seed);
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  std::unique_ptr<tide::Engine> engine;
  tide::Status status = tide::Engine::Open(dir, &engine);
  if (!status.ok() || !engine) {
    Fail("open", seed, -1, status.ToString());
    return false;
  }
  Rng rng{seed ^ 0x51ED270B1234567Full};
  const int alphabet = static_cast<int>(seed % 2);
  Oracle oracle;
  std::unique_ptr<tide::Snapshot> snapshot;
  Oracle snapshot_oracle;
  int snapshot_step = -1;
  const int snapshot_at = 60 + static_cast<int>(seed % 17);
  const int snapshot_delay = 18;
  uint64_t state_hash = 1469598103934665603ull;
  auto mix_string = [&state_hash](const std::string& text) {
    for (unsigned char c : text) {
      state_hash ^= c;
      state_hash *= 1099511628211ull;
    }
    state_hash ^= 0xffu;
    state_hash *= 1099511628211ull;
  };
  for (int step = 0; step < ops_per_seed; ++step) {
    if (step == snapshot_at && !snapshot) {
      snapshot = engine->CreateSnapshot();
      snapshot_oracle = oracle;
      snapshot_step = step;
      if (!snapshot) {
        Fail("create_snapshot", seed, step, "null snapshot");
        return false;
      }
      ++*snapshots;
    }
    const int count = 1 + static_cast<int>(rng.Range(12));
    tide::WriteBatch batch;
    for (int j = 0; j < count; ++j) {
      const std::string key = MakeKey(&rng, alphabet);
      if (rng.Range(100) < 28) {
        batch.Delete(key);
        oracle.erase(key);
        ++*tombstones;
      } else {
        const std::string value = MakeValue(&rng);
        batch.Put(key, value);
        oracle[key] = value;
      }
    }
    status = engine->Write(batch, step % 97 == 0);
    if (!status.ok()) {
      Fail("write", seed, step, status.ToString());
      return false;
    }
    for (int p = 0; p < 6; ++p) {
      if (!CheckGet(*engine, oracle, MakeKey(&rng, alphabet), "get", seed, step))
        return false;
    }
    const auto& prefixes = Prefixes(alphabet);
    for (int p = 0; p < 4; ++p) {
      const std::string& prefix = prefixes[static_cast<size_t>(rng.Range(prefixes.size()))];
      static const size_t kLimits[] = {0, 1, 3, 7, 50, 400};
      const size_t limit = kLimits[rng.Range(6)];
      if (!CheckScan(*engine, oracle, prefix, limit, "scan", seed, step))
        return false;
    }
    if (snapshot && step >= snapshot_step + snapshot_delay) {
      for (int p = 0; p < 6; ++p) {
        const std::string key = MakeKey(&rng, alphabet);
        std::string value;
        bool found = false;
        tide::Status snap_status = snapshot->Get(key, &value, &found);
        auto it = snapshot_oracle.find(key);
        const bool expected_found = it != snapshot_oracle.end();
        if (!snap_status.ok() || found != expected_found || (found && value != it->second)) {
          Fail("snapshot_get", seed, step, "snapshot changed");
          return false;
        }
      }
      for (int p = 0; p < 3; ++p) {
        const std::string& prefix = prefixes[static_cast<size_t>(rng.Range(prefixes.size()))];
        std::vector<std::pair<std::string, std::string>> actual;
        tide::Status snap_status = snapshot->ScanPrefix(prefix, 25, &actual);
        auto expected = OracleScan(snapshot_oracle, prefix, 25);
        if (!snap_status.ok() || actual != expected) {
          Fail("snapshot_scan", seed, step, "snapshot changed");
          return false;
        }
      }
      snapshot.reset();
    }
    if (step % 23 == 0) {
      status = engine->Flush();
      if (!status.ok()) {
        Fail("flush", seed, step, status.ToString());
        return false;
      }
    }
    if (step % 47 == 0) {
      status = engine->Compact();
      if (!status.ok()) {
        Fail("compact", seed, step, status.ToString());
        return false;
      }
    }
  }
  for (const auto& [key, value] : oracle) {
    (void)value;
    if (!CheckGet(*engine, oracle, key, "final_get", seed, ops_per_seed))
      return false;
  }
  {
    std::vector<std::pair<std::string, std::string>> actual;
    status = engine->ScanPrefix("", oracle.size() + 16, &actual);
    std::vector<std::pair<std::string, std::string>> expected(oracle.begin(), oracle.end());
    if (!status.ok() || actual != expected) {
      size_t extra = 0;
      size_t missing = 0;
      for (const auto& [key, value] : actual) {
        (void)value;
        if (oracle.find(key) == oracle.end()) {
          if (extra < 6) {
            std::fprintf(stderr, "EXTRA_KEY seed=%llu key=", static_cast<unsigned long long>(seed));
            for (unsigned char c : key)
              std::fprintf(stderr, "%02x", c);
            std::fprintf(stderr, "\n");
          }
          ++extra;
        }
      }
      for (const auto& [key, value] : oracle) {
        (void)value;
        if (std::find_if(actual.begin(), actual.end(),
                         [&key](const auto& item) { return item.first == key; }) == actual.end()) {
          ++missing;
        }
      }
      Fail("final_full_scan", seed, ops_per_seed,
           "expected=" + std::to_string(expected.size()) +
               " actual=" + std::to_string(actual.size()) + " extra=" + std::to_string(extra) +
               " missing=" + std::to_string(missing));
      return false;
    }
  }
  mix_string(std::to_string(seed));
  for (const auto& [key, value] : oracle) {
    mix_string(key);
    mix_string(value);
  }
  *running_checksum = SplitMix64(*running_checksum ^ state_hash);
  status = engine->Close();
  if (!status.ok()) {
    Fail("close", seed, ops_per_seed, status.ToString());
    return false;
  }
  return true;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: oracle_test <tmp_root> [seeds] [ops_per_seed] [base_seed]\n");
    return 64;
  }
  const std::string root = argv[1];
  const int seeds = argc > 2 ? std::atoi(argv[2]) : 100;
  const int ops_per_seed = argc > 3 ? std::atoi(argv[3]) : 400;
  const uint64_t base_seed = argc > 4 ? std::strtoull(argv[4], nullptr, 10) : 14251ull;
  std::error_code ec;
  std::filesystem::create_directories(root, ec);
  uint64_t checksum = 1469598103934665603ull;
  uint64_t snapshots = 0;
  uint64_t tombstones = 0;
  for (int i = 0; i < seeds; ++i) {
    const uint64_t seed = SplitMix64(base_seed + static_cast<uint64_t>(i) * 7919ull);
    if (!RunSeed(root, seed, ops_per_seed, &checksum, &snapshots, &tombstones)) {
      std::printf("ORACLE_FAILED\n");
      return 1;
    }
  }
  if (failures != 0)
    return 1;
  std::printf(
      "ORACLE_OK seeds=%d ops_per_seed=%d base_seed=%llu checksum=%016llx snapshots=%llu "
      "tombstones=%llu\n",
      seeds, ops_per_seed, static_cast<unsigned long long>(base_seed),
      static_cast<unsigned long long>(checksum), static_cast<unsigned long long>(snapshots),
      static_cast<unsigned long long>(tombstones));
  std::printf("SNAPSHOT_OK snapshots=%llu\n", static_cast<unsigned long long>(snapshots));
  return 0;
}

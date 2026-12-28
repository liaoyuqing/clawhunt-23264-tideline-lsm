// Visible smoke test. Protected file: do not modify.
#include <tideline/tideline.h>

#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {

int failures = 0;

void Check(bool condition, const char* what) {
  if (!condition) {
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
  }
}

std::string Value(char fill, size_t length) {
  return std::string(length, fill);
}

}  // namespace

int main(int argc, char** argv) {
  const std::string dir = argc > 1 ? argv[1] : "/tmp/tideline-selftest";
  std::unique_ptr<tideline::Engine> engine;
  tideline::Status status = tideline::Engine::Open(dir, &engine);
  Check(status.ok(), "open");
  if (!status.ok())
    return 1;
  status = engine->Put("alpha", Value('a', 32), true);
  Check(status.ok(), "put alpha");
  status = engine->Put("beta", Value('b', 32), true);
  Check(status.ok(), "put beta");
  std::string value;
  bool found = false;
  status = engine->Get("alpha", &value, &found);
  Check(status.ok() && found && value == Value('a', 32), "get alpha");
  std::unique_ptr<tideline::Snapshot> snapshot = engine->CreateSnapshot();
  Check(snapshot != nullptr, "snapshot");
  engine->Delete("alpha", true);
  std::vector<std::pair<std::string, std::string>> entries;
  status = engine->ScanPrefix("", 10, &entries);
  Check(status.ok() && entries.size() == 1 && entries[0].first == "beta", "scan live");
  status = snapshot->Get("alpha", &value, &found);
  Check(status.ok() && found && value == Value('a', 32), "snapshot keeps alpha");
  status = snapshot->ScanPrefix("", 10, &entries);
  Check(status.ok() && entries.size() == 2, "snapshot scan");
  status = engine->Flush();
  Check(status.ok(), "flush");
  status = engine->Compact();
  Check(status.ok(), "compact");
  status = engine->Close();
  Check(status.ok(), "close");
  engine.reset();
  status = tideline::Engine::Open(dir, &engine);
  Check(status.ok(), "reopen");
  if (status.ok()) {
    status = engine->Get("alpha", &value, &found);
    Check(status.ok() && !found, "delete survives restart");
    status = engine->Get("beta", &value, &found);
    Check(status.ok() && found && value == Value('b', 32), "beta survives restart");
    status = engine->Close();
    Check(status.ok(), "close after reopen");
  }
  if (failures == 0) {
    std::printf("SELFTEST OK\n");
    return 0;
  }
  return 1;
}

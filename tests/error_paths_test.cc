// Hidden API error-path and boundary test.
#include <tideline/tideline.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {

namespace tide = tideline;
int failures = 0;

void Check(bool condition, const char* what) {
  if (!condition) {
    std::fprintf(stderr, "ERROR_PATH_FAIL %s\n", what);
    ++failures;
  }
}

}  // namespace

int main(int argc, char** argv) {
  const std::string root = argc > 1 ? argv[1] : "/tmp/tideline-error-paths";
  std::error_code ec;
  std::filesystem::remove_all(root, ec);
  std::filesystem::create_directories(root, ec);
  const std::string not_a_dir = root + "/plainfile";
  {
    std::ofstream out(not_a_dir, std::ios::binary | std::ios::trunc);
    out << "x";
  }
  std::unique_ptr<tide::Engine> engine;
  tide::Status status = tide::Engine::Open(not_a_dir, &engine);
  Check(!status.ok() && engine == nullptr, "open regular file as database dir must fail");
  std::filesystem::remove(not_a_dir, ec);
  status = tide::Engine::Open(root + "/db", &engine);
  Check(status.ok() && engine != nullptr, "open database");
  if (!status.ok() || !engine)
    return 1;

  tide::WriteBatch empty;
  Check(engine->Write(empty, true).ok(), "empty batch is a no-op");
  tide::WriteBatch bad;
  bad.Put("", "v");
  Check(engine->Write(bad, true).code() == tide::StatusCode::kInvalidArgument,
        "empty key rejected");
  bad = tide::WriteBatch();
  bad.Put(std::string(tide::kMaxKeyBytes + 1, 'k'), "v");
  Check(engine->Write(bad, true).code() == tide::StatusCode::kInvalidArgument,
        "oversized key rejected");
  bad = tide::WriteBatch();
  bad.Put("k", std::string(tide::kMaxValueBytes + 1, 'v'));
  Check(engine->Write(bad, true).code() == tide::StatusCode::kInvalidArgument,
        "oversized value rejected");
  Check(engine->Delete("", true).code() == tide::StatusCode::kInvalidArgument,
        "empty delete key rejected");

  Check(engine->Put("k", "v", true).ok(), "put k");
  std::vector<std::pair<std::string, std::string>> out;
  status = engine->ScanPrefix("", 0, &out);
  Check(status.ok() && out.empty(), "limit zero returns empty");
  status = engine->ScanPrefix("k", 5, &out);
  Check(status.ok() && out.size() == 1 && out[0].first == "k", "prefix scan k");
  std::string value;
  bool found = false;
  status = engine->Get("missing", &value, &found);
  Check(status.ok() && !found, "missing key not found");
  Check(engine->Delete("k", true).ok(), "delete k");
  status = engine->Get("k", &value, &found);
  Check(status.ok() && !found, "deleted key not found");
  Check(engine->Put(std::string("\xff\xff"), "z", true).ok(), "put 0xff key");
  status = engine->ScanPrefix(std::string("\xff"), 10, &out);
  Check(status.ok() && out.size() == 1 && out[0].second == "z", "0xff prefix scan");
  Check(engine->Flush().ok(), "flush");
  Check(engine->Compact().ok(), "compact");
  Check(engine->Close().ok(), "close");
  Check(engine->Close().ok(), "double close is idempotent");
  Check(!engine->Put("k", "v", true).ok(), "write after close must fail");
  status = engine->Get("k", &value, &found);
  Check(!status.ok(), "get after close must fail");
  status = engine->ScanPrefix("", 1, &out);
  Check(!status.ok(), "scan after close must fail");
  engine.reset();

  status = tide::Engine::Open(root + "/db", &engine);
  Check(status.ok() && engine != nullptr, "reopen database");
  if (status.ok() && engine) {
    status = engine->Get(std::string("\xff\xff"), &value, &found);
    Check(status.ok() && found && value == "z", "0xff key survives restart");
    status = engine->Get("k", &value, &found);
    Check(status.ok() && !found, "deleted key stays deleted after restart");
    Check(engine->Close().ok(), "final close");
  }
  if (failures == 0) {
    std::printf("ERROR_PATHS_OK\n");
    return 0;
  }
  return 1;
}

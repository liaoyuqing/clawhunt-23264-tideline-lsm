// Hidden crash-recovery worker. Crash modes deliberately end with SIGKILL.
#include <tideline/tideline.h>

#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <utility>

namespace {

namespace tide = tideline;
constexpr int kPerBatch = 16;

std::string KeyFor(int index) {
  char buffer[32];
  std::snprintf(buffer, sizeof(buffer), "k%06d", index);
  return buffer;
}

std::string ValueFor(int index) {
  return std::string(64, static_cast<char>('a' + (index % 26)));
}

void FillBatch(int batch, tide::WriteBatch* write_batch) {
  for (int j = 0; j < kPerBatch; ++j) {
    const int index = batch * kPerBatch + j;
    write_batch->Put(KeyFor(index), ValueFor(index));
  }
}

int WriteBatches(tide::Engine* engine, int batches, bool flush_each_five) {
  for (int batch = 0; batch < batches; ++batch) {
    tide::WriteBatch write_batch;
    FillBatch(batch, &write_batch);
    if (!engine->Write(write_batch, true).ok())
      return 2;
    if (flush_each_five && (batch % 5) == 4) {
      if (!engine->Flush().ok())
        return 2;
    }
  }
  return 0;
}

int Verify(const std::string& dir, int batches, const std::string& mode) {
  std::unique_ptr<tide::Engine> engine;
  tide::Status status = tide::Engine::Open(dir, &engine);
  if (!status.ok() || !engine) {
    std::fprintf(stderr, "VERIFY_FAIL open %s\n", status.ToString().c_str());
    return 1;
  }
  const int full = batches * kPerBatch;
  const int required = mode == "full" ? full : (batches - 1) * kPerBatch;
  int missing = 0;
  int wrong = 0;
  for (int i = 0; i < required; ++i) {
    std::string value;
    bool found = false;
    status = engine->Get(KeyFor(i), &value, &found);
    if (!status.ok()) {
      std::fprintf(stderr, "VERIFY_FAIL status %s\n", status.ToString().c_str());
      return 1;
    }
    if (!found) {
      ++missing;
    } else if (value != ValueFor(i)) {
      ++wrong;
    }
  }
  if (missing != 0 || wrong != 0) {
    std::fprintf(stderr, "VERIFY_FAIL missing=%d wrong=%d mode=%s\n", missing, wrong, mode.c_str());
    return 1;
  }
  if (mode == "minuslast") {
    int present = 0;
    for (int i = required; i < full; ++i) {
      std::string value;
      bool found = false;
      status = engine->Get(KeyFor(i), &value, &found);
      if (!status.ok())
        return 1;
      if (found) {
        if (value != ValueFor(i))
          return 1;
        ++present;
      }
    }
    if (present != 0 && present != kPerBatch) {
      std::fprintf(stderr, "VERIFY_FAIL partial_last_batch present=%d\n", present);
      return 1;
    }
    std::printf("VERIFY_OK mode=minuslast batches=%d last_batch_present=%d\n", batches, present);
  } else {
    std::printf("VERIFY_OK mode=full batches=%d keys=%d\n", batches, full);
  }
  status = engine->Close();
  if (!status.ok())
    return 1;
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 4) {
    std::fprintf(stderr, "usage: crash_worker <mode> <dir> <batches> [full|minuslast]\n");
    return 64;
  }
  const std::string mode = argv[1];
  const std::string dir = argv[2];
  const int batches = std::atoi(argv[3]);
  if (mode == "verify") {
    const std::string verify_mode = argc > 4 ? argv[4] : "full";
    return Verify(dir, batches, verify_mode);
  }
  std::unique_ptr<tide::Engine> engine;
  tide::Status status = tide::Engine::Open(dir, &engine);
  if (!status.ok() || !engine) {
    std::fprintf(stderr, "OPEN_FAIL %s\n", status.ToString().c_str());
    return 2;
  }
  if (mode == "ack") {
    int rc = WriteBatches(engine.get(), batches, false);
    if (rc != 0)
      return rc;
    std::printf("ACKED\n");
    std::fflush(stdout);
    std::raise(SIGKILL);
    return 0;
  }
  if (mode == "flush") {
    int rc = WriteBatches(engine.get(), batches, false);
    if (rc != 0)
      return rc;
    if (!engine->Flush().ok())
      return 2;
    std::printf("FLUSHED\n");
    std::fflush(stdout);
    std::raise(SIGKILL);
    return 0;
  }
  if (mode == "compact") {
    int rc = WriteBatches(engine.get(), batches, true);
    if (rc != 0)
      return rc;
    std::thread compactor([&engine]() { engine->Compact(); });
    std::this_thread::sleep_for(std::chrono::milliseconds(8));
    std::printf("COMPACTING\n");
    std::fflush(stdout);
    std::raise(SIGKILL);
    compactor.join();
    return 0;
  }
  if (mode == "clean") {
    int rc = WriteBatches(engine.get(), batches, false);
    if (rc != 0)
      return rc;
    if (!engine->Close().ok())
      return 2;
    std::printf("CLEAN\n");
    return 0;
  }
  std::fprintf(stderr, "unknown mode\n");
  return 64;
}

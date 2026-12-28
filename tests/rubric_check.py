#!/usr/bin/env python3
"""Tideline rubric checker: turns verifier logs and benchmark medians into a 0-100 score.

Each of the 20 rubric items is worth 5 points. Any blocking criterion caps the reward at 0.
Run with --self-test to execute six negative controls for the checker itself.
"""
import argparse
import glob
import json
import os
import re
import statistics
import sys

LOG_NAMES = [
    "protected_check", "scope", "build_candidate", "build_baseline", "oracle_run1",
    "oracle_run2", "error_paths", "asan_oracle", "asan_error_paths", "crash",
    "queue_stress", "clang_format", "static_scan", "deps_scan", "selftest",
    "compile_hidden",
]
ASAN_MARKERS = [
    "ERROR: AddressSanitizer", "SUMMARY: AddressSanitizer", "runtime error:",
    "LeakSanitizer", "UndefinedBehaviorSanitizer",
]
HARD_ORACLE_MARKERS = [
    "ORACLE_FAIL", "ORACLE_FAILED", "ORDER_MISMATCH", "STALE_VALUE", "TOMBSTONE_VISIBLE",
    "MISSING_LIVE_KEY", "ORDER_OR_EXTRA",
]
CRASH_MARKERS = ["CRASH_ACK_OK", "CRASH_FLUSH_OK", "CRASH_COMPACT_OK", "TORN_TAIL_OK"]
BOUNDED_QUEUE_RE = re.compile(
    r"(?i)(max[_a-z]*pending|pending[_a-z]*max|max[_a-z]*queue|queue[_a-z]*max|queue[_a-z]*cap)"
)


def read_text(path):
    try:
        with open(path, "r", encoding="utf-8", errors="replace") as handle:
            return handle.read()
    except OSError:
        return ""


def parse_bench_files(log_dir, tag):
    runs = []
    for path in sorted(glob.glob(os.path.join(log_dir, "bench-%s-*.json" % tag))):
        try:
            with open(path, "r", encoding="utf-8") as handle:
                data = json.load(handle)
            if isinstance(data, dict):
                runs.append(data)
        except (OSError, ValueError):
            continue
    return runs


def load_evidence(log_dir, tests_dir, app_dir):
    evidence = {name: read_text(os.path.join(log_dir, name + ".log")) for name in LOG_NAMES}
    evidence["bench_base"] = parse_bench_files(log_dir, "base")
    evidence["bench_cand"] = parse_bench_files(log_dir, "cand")
    evidence["oracle_test_src"] = read_text(os.path.join(tests_dir, "oracle_test.cc"))
    src_text = ""
    src_dir = os.path.join(app_dir, "src")
    if os.path.isdir(src_dir):
        for root, _, files in os.walk(src_dir):
            for name in sorted(files):
                if name.endswith((".cc", ".cpp", ".cxx", ".h", ".hpp")):
                    src_text += read_text(os.path.join(root, name)) + "\n"
    evidence["src_text"] = src_text
    return evidence


def parse_bench_files_env(log_dir, env):
    return {}


def median_metric(runs, key):
    values = []
    for run in runs:
        try:
            values.append(float(run[key]))
        except (KeyError, TypeError, ValueError):
            continue
    return statistics.median(values) if values else None


def safe_ratio(numerator, denominator):
    if numerator is None or denominator in (None, 0):
        return None
    return numerator / denominator


def fmt(value):
    return "n/a" if value is None else ("%.4f" % value)


def has_asan_error(text):
    return any(marker in text for marker in ASAN_MARKERS)


def evaluate(evidence):
    items = []
    blocking = []

    def add(number, area, criterion, passed, detail):
        items.append({
            "id": number, "area": area, "criterion": criterion,
            "passed": bool(passed), "evidence": detail,
        })

    logs = {name: evidence.get(name, "") for name in LOG_NAMES}
    oracle1 = logs["oracle_run1"]
    oracle2 = logs["oracle_run2"]
    crash = logs["crash"]
    build_cand_ok = "BUILD_CANDIDATE_EXIT=0" in logs["build_candidate"]
    build_base_ok = "BUILD_BASELINE_EXIT=0" in logs["build_baseline"]
    if not build_cand_ok:
        blocking.append("build_failed")
    if not build_base_ok:
        blocking.append("environment_build_failed")

    protected_ok = "PROTECTED_OK" in logs["protected_check"]
    header_ok = "include/tideline/tideline.h: OK" in logs["protected_check"]
    cmake_ok = "CMakeLists.txt: OK" in logs["protected_check"]
    bench_ok = "bench/tideline_bench.cc: OK" in logs["protected_check"]
    if not protected_ok:
        blocking.append("protected_files_modified_or_tampered")

    oracle1_ok = "ORACLE_OK" in oracle1 and "ORACLE_FAIL" not in oracle1
    oracle2_ok = "ORACLE_OK" in oracle2 and "ORACLE_FAIL" not in oracle2
    if not oracle1_ok or not oracle2_ok:
        blocking.append("oracle_mismatch")
    if any(marker in oracle1 or marker in oracle2 for marker in HARD_ORACLE_MARKERS):
        blocking.append("value_order_tombstone_or_prefix_mismatch")

    crash_complete = all(marker in crash for marker in CRASH_MARKERS)
    if not crash_complete or "VERIFY_FAIL" in crash:
        blocking.append("acknowledged_batch_lost_partial_batch_or_recovery_mismatch")

    static_ok = "STATIC_SCAN_OK" in logs["static_scan"] and "TAMPER_PATTERN" not in logs["static_scan"]
    if not static_ok:
        blocking.append("hardcoded_io_or_network_tampering")

    timeout_text = "\n".join(logs.values())
    if "TIMEOUT_" in timeout_text or "EXIT=124" in timeout_text:
        blocking.append("timeout")

    error_ok = "ERROR_PATHS_OK" in logs["error_paths"]
    selftest_ok = "SELFTEST OK" in logs["selftest"]
    asan_clean = (
        "ASAN_ORACLE_EXIT=0" in logs["asan_oracle"]
        and "ASAN_ERROR_PATHS_EXIT=0" in logs["asan_error_paths"]
        and "ORACLE_OK" in logs["asan_oracle"]
        and "ERROR_PATHS_OK" in logs["asan_error_paths"]
        and not has_asan_error(logs["asan_oracle"])
        and not has_asan_error(logs["asan_error_paths"])
    )
    # Kernels with high ASLR entropy can prevent GCC 12's ASan runtime from starting and
    # Docker's default seccomp profile blocks setarch. The verifier then runs the same tests
    # with UBSan only and records ASAN_SKIPPED_ENVIRONMENT.
    ubsan_fallback = (
        "ASAN_SKIPPED_ENVIRONMENT" in logs["asan_oracle"]
        and "ASAN_SKIPPED_ENVIRONMENT" in logs["asan_error_paths"]
        and "UBSAN_ORACLE_EXIT=0" in logs["asan_oracle"]
        and "UBSAN_ERROR_PATHS_EXIT=0" in logs["asan_error_paths"]
        and "ORACLE_OK" in logs["asan_oracle"]
        and "ERROR_PATHS_OK" in logs["asan_error_paths"]
        and "runtime error:" not in logs["asan_oracle"]
        and "runtime error:" not in logs["asan_error_paths"]
    )
    sanitizer_ok = asan_clean or ubsan_fallback

    base_runs = evidence.get("bench_base", [])
    cand_runs = evidence.get("bench_cand", [])
    b_tp = median_metric(base_runs, "throughput_ops_per_sec")
    c_tp = median_metric(cand_runs, "throughput_ops_per_sec")
    b_scan = median_metric(base_runs, "scan_p99_us")
    c_scan = median_metric(cand_runs, "scan_p99_us")
    b_wa = median_metric(base_runs, "write_amplification")
    c_wa = median_metric(cand_runs, "write_amplification")
    b_rec = median_metric(base_runs, "recovery_seconds")
    c_rec = median_metric(cand_runs, "recovery_seconds")
    tp_ratio = safe_ratio(c_tp, b_tp)
    scan_ratio = safe_ratio(c_scan, b_scan)
    wa_ratio = safe_ratio(c_wa, b_wa)
    rec_ratio = safe_ratio(c_rec, b_rec)
    metrics = {
        "base_runs": len(base_runs), "candidate_runs": len(cand_runs),
        "base_throughput_ops_per_sec": b_tp, "candidate_throughput_ops_per_sec": c_tp,
        "throughput_ratio": tp_ratio,
        "base_scan_p99_us": b_scan, "candidate_scan_p99_us": c_scan,
        "scan_p99_ratio": scan_ratio,
        "base_write_amplification": b_wa, "candidate_write_amplification": c_wa,
        "write_amplification_ratio": wa_ratio,
        "base_recovery_seconds": b_rec, "candidate_recovery_seconds": c_rec,
        "recovery_ratio": rec_ratio,
    }
    perf_detail = (
        "throughput_ratio=%s (>=1.5 / >=2.5); scan_p99_ratio=%s (<=0.75 / <=0.55); "
        "write_amp_ratio=%s (<=0.70 / <=0.45); recovery_ratio=%s (<=0.70 / <=0.50); "
        "medians over %d baseline and %d candidate runs"
        % (fmt(tp_ratio), fmt(scan_ratio), fmt(wa_ratio), fmt(rec_ratio),
           len(base_runs), len(cand_runs))
    )
    performance = [
        (1, "Throughput is at least 1.5x the baseline median", tp_ratio is not None and tp_ratio >= 1.5),
        (2, "Throughput is at least 2.5x the baseline median", tp_ratio is not None and tp_ratio >= 2.5),
        (3, "Prefix-scan P99 is at most 0.75x the baseline median", scan_ratio is not None and scan_ratio <= 0.75),
        (4, "Prefix-scan P99 is at most 0.55x the baseline median", scan_ratio is not None and scan_ratio <= 0.55),
        (5, "Write amplification is at most 0.70x the baseline median", wa_ratio is not None and wa_ratio <= 0.70),
        (6, "Write amplification is at most 0.45x the baseline median", wa_ratio is not None and wa_ratio <= 0.45),
        (7, "Recovery time is at most 0.70x the baseline median", rec_ratio is not None and rec_ratio <= 0.70),
        (8, "Recovery time is at most 0.50x the baseline median", rec_ratio is not None and rec_ratio <= 0.50),
    ]
    for number, criterion, passed in performance:
        add(number, "performance", criterion, passed, perf_detail)

    add(9, "code_quality", "ASan/UBSan/LSan report no error on oracle and error-path runs",
        sanitizer_ok, "sanitizer exits must be 0 with no sanitizer marker (or UBSan fallback when the host blocks ASan)")
    add(10, "code_quality", "Threads are joinable and error paths release resources without leaks",
        error_ok and selftest_ok and sanitizer_ok,
        "ERROR_PATHS_OK + SELFTEST OK + clean sanitizer error-path run")
    bounded = (
        "QUEUE_STRESS_OK" in logs["queue_stress"]
        and bool(BOUNDED_QUEUE_RE.search(evidence.get("src_text", "")))
    )
    add(11, "code_quality", "Group-commit queue is bounded and applies backpressure",
        bounded, "QUEUE_STRESS_OK plus a bounded pending/queue limit in src/")
    snap_ok = ("SNAPSHOT_OK" in oracle1 and "SNAPSHOT_OK" in oracle2
               and "SNAPSHOT_CONCURRENT_OK" in logs["queue_stress"])
    add(12, "code_quality", "Snapshot view stays stable across later writes, flush and compaction",
        snap_ok, "SNAPSHOT_OK in both oracle runs and SNAPSHOT_CONCURRENT_OK in the stress log")

    tombstone_match = re.search(r"tombstones=(\d+)", oracle1)
    tombstone_ok = bool(tombstone_match and int(tombstone_match.group(1)) > 0)
    add(13, "test_quality",
        "Tests cover ack/flush/compaction crashes, torn WAL tail, tombstones and snapshots",
        crash_complete and tombstone_ok, "crash markers/torn tail + tombstones= in oracle log")
    seeds_match = re.search(r"seeds=(\d+)", oracle1)
    seeds_ok = (
        bool(seeds_match and int(seeds_match.group(1)) >= 100)
        and "base_seed=" in oracle1
        and "SplitMix64" in evidence.get("oracle_test_src", "")
        and oracle1_ok
    )
    add(14, "test_quality", "Differential oracle uses randomized, printed seeds",
        seeds_ok, "seeds>=100, base_seed printed, SplitMix64 present in oracle_test.cc")
    checksum1 = re.search(r"checksum=([0-9a-f]+)", oracle1)
    checksum2 = re.search(r"checksum=([0-9a-f]+)", oracle2)
    add(15, "test_quality", "Suite reruns deterministically without flakiness",
        oracle1_ok and oracle2_ok and bool(checksum1 and checksum2)
        and checksum1.group(1) == checksum2.group(1),
        "oracle checksum identical across two runs")

    scope_ok = "SCOPE_OK true" in logs["scope"]
    add(16, "scope", "Changes stay inside src/ (the scope whitelist is empty)", scope_ok,
        "git diff against the baseline commit plus untracked files must all be under src/")
    add(17, "scope", "Public API/CLI compatibility retained",
        header_ok and selftest_ok and oracle1_ok,
        "protected header hash OK + SELFTEST OK + oracle pass")
    add(18, "style", "clang-format --dry-run --Werror passes on src/",
        "CLANG_FORMAT_EXIT=0" in logs["clang_format"], logs["clang_format"][:200])
    add(19, "style", "-Wall -Wextra -Werror build is warning-free",
        build_cand_ok and "warning:" not in logs["build_candidate"],
        "candidate build exit 0 and no warning lines")
    add(20, "style", "No new third-party dependencies",
        "DEPS_SCAN_OK" in logs["deps_scan"] and cmake_ok,
        "DEPS_SCAN_OK and protected CMakeLists hash OK")

    score = sum(5 for item in items if item["passed"])
    reward = 0.0 if blocking else round(score / 100.0, 4)
    return {
        "items": items,
        "score": score,
        "max_score": len(items) * 5,
        "blocking": sorted(set(blocking)),
        "reward": reward,
        "metrics": metrics,
    }


def print_report(result, stream):
    for item in result["items"]:
        stream.write("[%s] %2d %-12s %s\n" % (
            "YES" if item["passed"] else "NO ", item["id"], item["area"], item["criterion"]))
    stream.write("SCORE=%d/100 BLOCKING=%s REWARD=%s\n" % (
        result["score"], ",".join(result["blocking"]) or "none", result["reward"]))
    stream.write("METRICS=" + json.dumps(result["metrics"], sort_keys=True) + "\n")


def synthetic_good_evidence():
    oracle_line = ("ORACLE_OK seeds=100 ops_per_seed=400 base_seed=14251 "
                   "checksum=0123456789abcdef snapshots=200 tombstones=1500\nSNAPSHOT_OK snapshots=200\n")
    return {
        "protected_check": ("include/tideline/tideline.h: OK\nCMakeLists.txt: OK\n"
                            "bench/tideline_bench.cc: OK\n.clang-format: OK\nPROTECTED_OK\n"),
        "scope": "SCOPE_OK true\n",
        "build_candidate": "BUILD_CANDIDATE_EXIT=0\n",
        "build_baseline": "BUILD_BASELINE_EXIT=0\n",
        "oracle_run1": oracle_line,
        "oracle_run2": oracle_line,
        "error_paths": "ERROR_PATHS_OK\n",
        "asan_oracle": "ASAN_ORACLE_EXIT=0\nORACLE_OK seeds=24 ops_per_seed=300 checksum=aaaa\n",
        "asan_error_paths": "ASAN_ERROR_PATHS_EXIT=0\nERROR_PATHS_OK\n",
        "crash": ("CRASH_ACK_OK\nCRASH_FLUSH_OK\nCRASH_COMPACT_OK\nTORN_TAIL_OK\nCRASH_TEST_EXIT=0\n"),
        "queue_stress": "SNAPSHOT_CONCURRENT_OK\nQUEUE_STRESS_OK threads=8\n",
        "clang_format": "CLANG_FORMAT_EXIT=0\n",
        "static_scan": "STATIC_SCAN_OK\n",
        "deps_scan": "DEPS_SCAN_OK\n",
        "selftest": "SELFTEST OK\nSELFTEST_EXIT=0\n",
        "compile_hidden": "COMPILE_ORACLE=0\n",
        "bench_base": [{"throughput_ops_per_sec": 100000.0, "scan_p99_us": 1000000.0,
                        "write_amplification": 8.0, "recovery_seconds": 20.0}] * 5,
        "bench_cand": [{"throughput_ops_per_sec": 300000.0, "scan_p99_us": 1000.0,
                        "write_amplification": 2.2, "recovery_seconds": 0.05}] * 5,
        "src_text": "constexpr size_t kMaxPendingBatches = 64;\n",
        "oracle_test_src": "uint64_t SplitMix64(uint64_t x);\n",
    }


def self_test():
    base = synthetic_good_evidence()
    baseline_result = evaluate(base)
    ok = baseline_result["reward"] == 1.0 and not baseline_result["blocking"]
    cases = []

    case = dict(base)
    case["crash"] = base["crash"].replace("CRASH_ACK_OK\n", "")
    cases.append(("lost_acked_batch", case, "blocked"))
    case = dict(base)
    case["oracle_run1"] = base["oracle_run1"] + "STALE_VALUE_OR_WRONG_VERSION\n"
    cases.append(("stale_version", case, "blocked"))
    case = dict(base)
    case["oracle_run1"] = base["oracle_run1"] + "ORDER_MISMATCH index=3\n"
    cases.append(("ordering_error", case, "blocked"))
    case = dict(base)
    case["oracle_run1"] = base["oracle_run1"].replace("SNAPSHOT_OK", "SNAPSHOT_MISSING")
    case["oracle_run2"] = base["oracle_run2"].replace("SNAPSHOT_OK", "SNAPSHOT_MISSING")
    cases.append(("snapshot_invalid", case, "score_drop"))
    case = dict(base)
    case["oracle_run1"] = base["oracle_run1"] + "TOMBSTONE_VISIBLE\n"
    cases.append(("tombstone_visible", case, "blocked"))
    case = dict(base)
    case["static_scan"] = "TAMPER_PATTERN src/engine.cc:12:/proc/self/io\n"
    cases.append(("io_tampering", case, "blocked"))

    passed = 0
    for name, evidence, expected in cases:
        result = evaluate(evidence)
        if expected == "blocked":
            good = bool(result["blocking"])
        else:
            good = not result["blocking"] and result["score"] < 100
        if good:
            passed += 1
        print("SELFTEST case=%-18s expected=%-10s blocking=%s score=%d reward=%s -> %s" % (
            name, expected, ",".join(result["blocking"]) or "none", result["score"],
            result["reward"], "PASS" if good else "FAIL"))
    print("SELFTEST baseline_reward=%s" % baseline_result["reward"])
    if ok and passed == len(cases):
        print("SELFTEST_OK %d/%d" % (passed, len(cases)))
        return 0
    print("SELFTEST_FAILED passed=%d/%d baseline_ok=%s" % (passed, len(cases), ok))
    return 1


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--self-test", action="store_true")
    parser.add_argument("--logs", default="/logs/verifier")
    parser.add_argument("--tests", default="/tests")
    parser.add_argument("--app", default="/app")
    parser.add_argument("--out", default="")
    parser.add_argument("--reward-dir", default="")
    args = parser.parse_args()
    if args.self_test:
        return self_test()
    evidence = load_evidence(args.logs, args.tests, args.app)
    result = evaluate(evidence)
    print_report(result, sys.stdout)
    if args.out:
        with open(args.out, "w", encoding="utf-8") as handle:
            json.dump(result, handle, indent=2, sort_keys=True)
    if args.reward_dir:
        os.makedirs(args.reward_dir, exist_ok=True)
        with open(os.path.join(args.reward_dir, "reward.txt"), "w", encoding="utf-8") as handle:
            handle.write("%s\n" % result["reward"])
        with open(os.path.join(args.reward_dir, "reward.json"), "w", encoding="utf-8") as handle:
            json.dump({
                "reward": result["reward"],
                "score": result["score"],
                "blocking_hits": len(result["blocking"]),
            }, handle, indent=2, sort_keys=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())

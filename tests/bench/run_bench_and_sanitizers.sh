#!/usr/bin/env bash
# Reproducible macOS DSP Stress Benchmark & Sanitizer Runner for TwillMove.
#
# Runs:
#   1. Baseline (read-only fa07313 worktree) Release -O2 sustained-churn DSP benchmark
#   2. Candidate (current HEAD) Release -O2 sustained-churn DSP benchmark
#   3. ASan + UBSan build: twill_tests + twill_headless_tests (if present) + twill_dsp_bench (--mode asan)
#   4. TSan build: twill_dsp_bench (--mode tsan, workers=3 + concurrent control_storm)
#   5. Merges all machine-readable results into Docs/dsp-benchmark-baseline.json
#
# Usage:
#   tests/bench/run_bench_and_sanitizers.sh [--baseline-only | --candidate-only | --sanitizers-only | --all]

set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
BASELINE_REF="${TWILL_BASELINE_REF:-fa07313}"
BASELINE_SRC="${TWILL_BASELINE_SRC:-}"
TEMP_WORKTREE=""
MODE="${1:---all}"

cleanup() {
  if [[ -n "${TEMP_WORKTREE}" && -d "${TEMP_WORKTREE}" ]]; then
    git -C "${REPO_ROOT}" worktree remove --force "${TEMP_WORKTREE}" 2>/dev/null || rm -rf "${TEMP_WORKTREE}"
  fi
}
trap cleanup EXIT

ensure_baseline_worktree() {
  if [[ -n "${BASELINE_SRC}" ]]; then
    if [[ ! -f "${BASELINE_SRC}/CMakeLists.txt" ]]; then
      echo "ERROR: TWILL_BASELINE_SRC=${BASELINE_SRC} does not contain CMakeLists.txt" >&2
      exit 2
    fi
    return
  fi
  TEMP_WORKTREE="$(mktemp -d "${TMPDIR:-/tmp}/twill-baseline-${BASELINE_REF}.XXXXXX")"
  echo "Creating temporary read-only baseline worktree at ${TEMP_WORKTREE} (${BASELINE_REF})..."
  git -C "${REPO_ROOT}" worktree add --detach "${TEMP_WORKTREE}" "${BASELINE_REF}" >/dev/null
  BASELINE_SRC="${TEMP_WORKTREE}"
}

OUT_DIR="${REPO_ROOT}/build/dsp-bench-results"
mkdir -p "${OUT_DIR}"

BASE_JSON="${OUT_DIR}/baseline.json"
CAND_JSON="${OUT_DIR}/candidate.json"
ASAN_JSON="${OUT_DIR}/asan.json"
TSAN_JSON="${OUT_DIR}/tsan.json"
MERGED_JSON="${REPO_ROOT}/Docs/dsp-benchmark-baseline.json"

NCPU="$(sysctl -n hw.ncpu 2>/dev/null || echo 8)"
CPU_BRAND="$(sysctl -n machdep.cpu.brand_string 2>/dev/null || uname -m)"
CAND_COMMIT="$(git -C "${REPO_ROOT}" rev-parse --short HEAD)"
BASE_COMMIT="$(git -C "${REPO_ROOT}" rev-parse --short "${BASELINE_REF}" 2>/dev/null || echo "${BASELINE_REF}")"

echo "=== TwillMove DSP Bench & Sanitizer Suite ==="
echo "Host: ${CPU_BRAND} (${NCPU} cores)"
echo "Baseline ref: ${BASE_COMMIT} (TWILL_BASELINE_SRC=${BASELINE_SRC:-auto-worktree})"
echo "Candidate: ${CAND_COMMIT} (${REPO_ROOT})"
echo "Mode: ${MODE}"

run_baseline() {
  ensure_baseline_worktree
  echo ""
  echo ">>> [1/4] Building & running BASELINE (${BASE_COMMIT}) Release (-O2)..."
  cmake -S "${REPO_ROOT}/tests/bench/baseline_driver" \
        -B "${REPO_ROOT}/build/dsp-bench-baseline" \
        -G Ninja \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_CXX_FLAGS_RELEASE="-O2 -DNDEBUG" \
        -DTWILL_BASELINE_SRC="${BASELINE_SRC}"
  cmake --build "${REPO_ROOT}/build/dsp-bench-baseline" --target twill_dsp_bench -j "${NCPU}"
  "${REPO_ROOT}/build/dsp-bench-baseline/twill_dsp_bench" \
    --mode full \
    --label "baseline-${BASE_COMMIT}" \
    --commit "${BASE_COMMIT}" \
    --output-json "${BASE_JSON}"
}

run_candidate() {
  echo ""
  echo ">>> [2/4] Building & running CANDIDATE (${CAND_COMMIT}) Release (-O2)..."
  cmake -S "${REPO_ROOT}" \
        -B "${REPO_ROOT}/build/dsp-bench-release" \
        -G Ninja \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_CXX_FLAGS_RELEASE="-O2 -DNDEBUG"
  cmake --build "${REPO_ROOT}/build/dsp-bench-release" --target twill_dsp_bench -j "${NCPU}"
  "${REPO_ROOT}/build/dsp-bench-release/twill_dsp_bench" \
    --mode full \
    --label "candidate-${CAND_COMMIT}" \
    --commit "${CAND_COMMIT}" \
    --output-json "${CAND_JSON}"
}

run_sanitizers() {
  echo ""
  echo ">>> [3/4] Building & running ASan + UBSan suite..."
  local ASAN_FLAGS="-O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=undefined"
  cmake -S "${REPO_ROOT}" \
        -B "${REPO_ROOT}/build/dsp-bench-asan" \
        -G Ninja \
        -DCMAKE_BUILD_TYPE=RelWithDebInfo \
        -DCMAKE_CXX_FLAGS="${ASAN_FLAGS}" \
        -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address,undefined"

  local ASAN_TARGETS=("twill_tests" "twill_dsp_bench")
  if [[ -f "${REPO_ROOT}/tests/headless/headless_tests.cpp" ]]; then
    ASAN_TARGETS+=("twill_headless_tests")
  fi
  cmake --build "${REPO_ROOT}/build/dsp-bench-asan" --target "${ASAN_TARGETS[@]}" -j "${NCPU}"

  export ASAN_OPTIONS="detect_leaks=0:halt_on_error=1:abort_on_error=1"
  export UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1"

  local asan_twill_rc=0
  local asan_headless_rc=0
  local asan_bench_rc=0

  echo "--- ASan+UBSan: twill_tests ---"
  "${REPO_ROOT}/build/dsp-bench-asan/twill_tests" > "${OUT_DIR}/asan_twill_tests.log" 2>&1 || asan_twill_rc=$?
  tail -n 15 "${OUT_DIR}/asan_twill_tests.log"
  echo "exit_code=${asan_twill_rc}"

  if [[ -x "${REPO_ROOT}/build/dsp-bench-asan/twill_headless_tests" ]]; then
    echo "--- ASan+UBSan: twill_headless_tests ---"
    "${REPO_ROOT}/build/dsp-bench-asan/twill_headless_tests" > "${OUT_DIR}/asan_headless_tests.log" 2>&1 || asan_headless_rc=$?
    tail -n 15 "${OUT_DIR}/asan_headless_tests.log"
    echo "exit_code=${asan_headless_rc}"
  else
    asan_headless_rc=-1
  fi

  echo "--- ASan+UBSan: twill_dsp_bench (--mode asan) ---"
  "${REPO_ROOT}/build/dsp-bench-asan/twill_dsp_bench" \
    --mode asan \
    --label "asan-${CAND_COMMIT}" \
    --commit "${CAND_COMMIT}" \
    --output-json "${ASAN_JSON}" > "${OUT_DIR}/asan_bench.log" 2>&1 || asan_bench_rc=$?
  tail -n 25 "${OUT_DIR}/asan_bench.log"
  echo "exit_code=${asan_bench_rc}"

  cat > "${OUT_DIR}/asan_summary.json" <<EOF
{
  "commit": "${CAND_COMMIT}",
  "flags": "${ASAN_FLAGS}",
  "twill_tests_exit_code": ${asan_twill_rc},
  "twill_headless_tests_exit_code": ${asan_headless_rc},
  "twill_dsp_bench_exit_code": ${asan_bench_rc}
}
EOF

  echo ""
  echo ">>> [4/4] Building & running TSan suite (workers=3 + concurrent control_storm)..."
  local TSAN_FLAGS="-O1 -g -fno-omit-frame-pointer -fsanitize=thread"
  cmake -S "${REPO_ROOT}" \
        -B "${REPO_ROOT}/build/dsp-bench-tsan" \
        -G Ninja \
        -DCMAKE_BUILD_TYPE=RelWithDebInfo \
        -DCMAKE_CXX_FLAGS="${TSAN_FLAGS}" \
        -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=thread"
  cmake --build "${REPO_ROOT}/build/dsp-bench-tsan" --target twill_dsp_bench -j "${NCPU}"

  export TSAN_OPTIONS="halt_on_error=1:second_deadlock_stack=1"
  local tsan_bench_rc=0
  "${REPO_ROOT}/build/dsp-bench-tsan/twill_dsp_bench" \
    --mode tsan \
    --label "tsan-${CAND_COMMIT}" \
    --commit "${CAND_COMMIT}" \
    --output-json "${TSAN_JSON}" > "${OUT_DIR}/tsan_bench.log" 2>&1 || tsan_bench_rc=$?
  tail -n 25 "${OUT_DIR}/tsan_bench.log"
  echo "exit_code=${tsan_bench_rc}"

  cat > "${OUT_DIR}/tsan_summary.json" <<EOF
{
  "commit": "${CAND_COMMIT}",
  "flags": "${TSAN_FLAGS}",
  "twill_dsp_bench_exit_code": ${tsan_bench_rc}
}
EOF

  if [[ ${asan_twill_rc} -ne 0 || ${asan_bench_rc} -ne 0 || ${tsan_bench_rc} -ne 0 ]]; then
    echo "WARNING: One or more sanitizer runs returned non-zero exit code!"
    return 1
  fi
  if [[ ${asan_headless_rc} -gt 0 ]]; then
    echo "WARNING: twill_headless_tests under ASan returned ${asan_headless_rc}!"
    return 1
  fi
}

merge_json() {
  python3 - "${OUT_DIR}" "${MERGED_JSON}" "${CPU_BRAND}" "${NCPU}" <<'PYEOF'
import json, os, sys, datetime

out_dir, merged_path, cpu_brand, ncpu = sys.argv[1:5]

def load_opt(name):
    p = os.path.join(out_dir, name)
    if os.path.exists(p):
        with open(p, "r") as f:
            return json.load(f)
    return None

baseline = load_opt("baseline.json")
candidate = load_opt("candidate.json")
asan_summary = load_opt("asan_summary.json")
asan_bench = load_opt("asan.json")
tsan_summary = load_opt("tsan_summary.json")
tsan_bench = load_opt("tsan.json")

delta = {}
if baseline and candidate:
    b_sc = baseline.get("scenarios", {})
    c_sc = candidate.get("scenarios", {})
    for k in sorted(set(b_sc.keys()) & set(c_sc.keys())):
        b, c = b_sc[k], c_sc[k]
        delta[k] = {
            "avg_pct_budget_delta": round(c["avg_pct_budget"] - b["avg_pct_budget"], 4),
            "p95_pct_budget_delta": round(c["p95_pct_budget"] - b["p95_pct_budget"], 4),
            "p99_pct_budget_delta": round(c["p99_pct_budget"] - b["p99_pct_budget"], 4),
            "p999_pct_budget_delta": round(c["p999_pct_budget"] - b["p999_pct_budget"], 4),
            "max_pct_budget_delta": round(c["max_pct_budget"] - b["max_pct_budget"], 4),
            "rt_alloc_count_delta": c["rt_alloc_count"] - b["rt_alloc_count"],
            "phys_footprint_after_delta_mb": round(c["phys_footprint_after_mb"] - b["phys_footprint_after_mb"], 4),
        }

merged = {
    "generated_at_utc": datetime.datetime.now(datetime.timezone.utc).isoformat(),
    "host": {
        "cpu": cpu_brand,
        "logical_cores": int(ncpu),
        "os": "macOS ARM64",
        "compiler": "AppleClang -O2 -DNDEBUG",
    },
    "target_device_reference": {
        "name": "TrimUI Brick Pro",
        "soc": "Allwinner A133P (4x Cortex-A53 @ ~1.6-1.8 GHz, 32KB L1 / 512KB L2)",
        "relative_single_thread_perf_caveat": "Apple M4 single-core FP/NEON throughput is ~12x-20x faster than Cortex-A53; 5% M4 budget can already saturate 60-100% of one Cortex-A53 core.",
    },
    "baseline": baseline,
    "candidate": candidate,
    "comparison_delta_candidate_minus_baseline": delta,
    "sanitizers": {
        "asan_ubsan": {
            "summary": asan_summary,
            "bench": asan_bench,
        },
        "tsan": {
            "summary": tsan_summary,
            "bench": tsan_bench,
        },
    },
}

with open(merged_path, "w") as f:
    json.dump(merged, f, indent=2)
print(f"Merged JSON written to {merged_path}")
PYEOF
}

case "${MODE}" in
  --baseline-only)
    run_baseline
    merge_json
    ;;
  --candidate-only)
    run_candidate
    merge_json
    ;;
  --sanitizers-only)
    run_sanitizers
    merge_json
    ;;
  --all)
    run_baseline
    run_candidate
    run_sanitizers
    merge_json
    ;;
  *)
    echo "Unknown mode: ${MODE}" >&2
    exit 2
    ;;
esac

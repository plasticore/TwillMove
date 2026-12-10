#!/bin/sh
# Run from the checkout by invoking tests/m0/run.sh, or pass a new evidence directory.
set -eu

source_root=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
baseline=835a9cd03bfe71ca16f84dc9798dfc9e7832d19c
if [ "$#" -gt 1 ]; then
    printf 'usage: %s [new-evidence-directory]\n' "$0" >&2
    exit 2
fi
if [ "$#" -eq 1 ]; then
    mkdir -- "$1"
    evidence=$(CDPATH= cd -- "$1" && pwd)
else
    evidence=$(mktemp -d "${TMPDIR:-/tmp}/twillmove-m0-evidence.XXXXXX")
fi
build=$(mktemp -d "${TMPDIR:-/tmp}/twillmove-m0-build.XXXXXX")
printf 'Evidence %s\nBuild %s\n' "$evidence" "$build"
cd -- "$source_root"
receipt="$evidence/manifest.txt"
stage=preflight

golden_hashes() {
    find tests/golden -type f -print | LC_ALL=C sort | while IFS= read -r path; do
        shasum -a 256 "$path" || exit 1
    done
}

finish() {
    status=$?
    trap - EXIT
    if [ -f "$evidence/golden-before.sha256" ]; then
        if golden_hashes > "$evidence/golden-after.sha256" &&
                diff -u "$evidence/golden-before.sha256" "$evidence/golden-after.sha256" > "$evidence/golden-diff.log"; then
            printf 'golden_unchanged=yes\n' >> "$receipt"
        else
            printf 'golden_unchanged=no-or-unverified\n' >> "$receipt"
            status=2
        fi
    fi
    printf 'last_stage=%s\nfinished_utc=%s\nexit=%s\n' "$stage" "$(date -u +%FT%TZ)" "$status" >> "$receipt"
    exit "$status"
}
trap finish EXIT

run() {
    stage=$1
    shift
    printf 'stage=%s command=' "$stage" >> "$receipt"
    printf ' [%s]' "$@" >> "$receipt"
    printf '\n' >> "$receipt"
    if "$@" > "$evidence/$stage.log" 2>&1; then
        printf 'stage=%s exit=0\n' "$stage" >> "$receipt"
    else
        code=$?
        printf 'stage=%s exit=%s\n' "$stage" "$code" >> "$receipt"
        cat "$evidence/$stage.log" >&2
        exit 2
    fi
}

verify_case() {
    test_name=$1
    run "anchor-$test_name" "$build/twill_tests" "$test_name"
    if ! awk -v name="$test_name" '
        $0 == "ok   " name { ++exact }
        /^[1-9][0-9]* tests, 0 failed checks$/ { ++summary }
        END { exit !(exact == 1 && summary == 1) }
    ' "$evidence/anchor-$test_name.log"; then
        printf 'Missing exact passing case or nonzero summary for %s\n' "$test_name" >&2
        exit 2
    fi
}

{
    printf 'started_utc=%s\n' "$(date -u +%FT%TZ)"
    printf 'source_baseline=%s\ntest_commit=%s\n' "$baseline" "$(git rev-parse HEAD)"
    printf 'source_tree=%s\nbuild=%s\n' "$(git rev-parse "$baseline:src")" "$build"
    git status --short --branch --untracked-files=all
    git remote -v
    uname -sm
    if [ "$(uname -s)" = Darwin ]; then sw_vers; fi
    cmake --version
    ninja --version
    c++ --version
    if command -v pkg-config >/dev/null 2>&1; then pkg-config --modversion sdl2 || true; fi
} > "$receipt"

git merge-base --is-ancestor "$baseline" HEAD
git diff --name-only "$baseline" > "$evidence/paths-from-baseline.txt"
awk '$0 != "CMakeLists.txt" && $0 !~ /^tests\/m0\// { print; invalid=1 } END { exit invalid }' \
    "$evidence/paths-from-baseline.txt"
if [ -n "$(git status --porcelain --untracked-files=all)" ]; then
    printf 'Commit the M0 test-only files before generating evidence tied to a test SHA.\n' >&2
    exit 2
fi
golden_hashes > "$evidence/golden-before.sha256"
test -s "$evidence/golden-before.sha256"

run configure cmake -S . -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DTWILL_M0_TESTS=ON
run build cmake --build "$build" --target twill twill_tests twill_m0_evidence
run ctest-list ctest --test-dir "$build" -N
awk '/Test +#[0-9]+: twill_tests$/ { found=1 } END { exit !found }' "$evidence/ctest-list.log"

for name in timing_at_120 time_signature undo_redo snapshot_handoff_under_load worker_threads_same_output; do
    verify_case "$name"
done
for repeat in 1 2; do
    run "offline-$repeat" "$build/twill_m0_evidence"
    awk '!/^PERF /' "$evidence/offline-$repeat.log" > "$evidence/semantic-$repeat.log"
    awk '/^PERF /' "$evidence/offline-$repeat.log" > "$evidence/timing-$repeat.log"
done
run semantic-diff diff -u "$evidence/semantic-1.log" "$evidence/semantic-2.log"
verify_case golden_render

run ctest ctest --test-dir "$build" --output-on-failure -V
awk '/[1-9][0-9]* tests, 0 failed checks$/ { found=1 } END { exit !found }' "$evidence/ctest.log"
awk '/^RESULT /' "$evidence/semantic-1.log" > "$evidence/subcase-results.txt"
stage=completed
if awk '$4 == "FAIL" { failed=1 } END { exit !failed }' "$evidence/subcase-results.txt"; then
    printf 'Offline regression completed. The trace contains failed safety subcases.\n'
    exit 1
fi
printf 'Offline regression completed. Review coverage gaps in the M0 report.\n'

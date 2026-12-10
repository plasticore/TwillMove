#!/bin/sh
# Verify the repairs against the frozen M0 stimuli in a fresh native build.
set -eu
if [ "$#" -ne 1 ]; then
    printf 'usage: %s NEW-EVIDENCE-DIRECTORY\n' "$0" >&2
    exit 2
fi
mkdir -- "$1"
evidence=$(CDPATH= cd -- "$1" && pwd)
source_root=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
build=$(mktemp -d "${TMPDIR:-/tmp}/twillmove-prerequisites.XXXXXX")
cd -- "$source_root"
{
    git rev-parse HEAD 'HEAD^{tree}'
    git status --short --branch --untracked-files=all
    printf 'build=%s\n' "$build"
    uname -sm
    cmake --version
    ninja --version
    c++ --version
} > "$evidence/manifest.txt"
git ls-files tests/golden | while IFS= read -r file; do shasum -a 256 "$file" || exit 1; done \
    > "$evidence/golden-before.sha256"
cmake -S . -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DTWILL_M0_TESTS=ON \
    > "$evidence/configure.log" 2>&1
cmake --build "$build" --parallel 6 --target twill twill_tests twill_m0_evidence \
    > "$evidence/build.log" 2>&1
ctest --test-dir "$build" --output-on-failure -V > "$evidence/ctest.log" 2>&1

for repeat in 1 2; do
    "$build/twill_m0_evidence" > "$evidence/trace-$repeat.log" 2>&1
    awk '!/^PERF /' "$evidence/trace-$repeat.log" > "$evidence/semantic-$repeat.log"
    awk '/^PERF /' "$evidence/trace-$repeat.log" > "$evidence/timing-$repeat.log"
done
diff -u "$evidence/semantic-1.log" "$evidence/semantic-2.log" > "$evidence/semantic-diff.log"
grep 'ok   snapshot_retirement_backpressure$' "$evidence/ctest.log"
grep 'ok   realtime_command_and_wire_ownership$' "$evidence/ctest.log"
grep 'ok   midi_sender_shares_wire_with_keyboard$' "$evidence/ctest.log"
grep 'ok   ui_midi_project_change_releases_old_route$' "$evidence/ctest.log"
grep 'ok   golden_render$' "$evidence/ctest.log"
# The integer models reproduce the baseline source decisions by design. The
# repaired lifecycle is checked by snapshot_retirement_backpressure in CTest.
awk '
    /^RESULT / && $3 !~ /model/ {
        print
        ++seen[$2]
        if ($4 != "PASS") bad=1
    }
    END {
        exit (bad || seen["G3"]<1 || seen["RT-02"]<1 || seen["RT-03"]<1 ||
              seen["RT-04"]<1 || seen["RT-05"]<1 || seen["RT-06"]<1 || seen["RT-07"]<1)
    }
' "$evidence/semantic-1.log" > "$evidence/actual-results.txt"
git ls-files tests/golden | while IFS= read -r file; do shasum -a 256 "$file" || exit 1; done \
    > "$evidence/golden-after.sha256"
cmp "$evidence/golden-before.sha256" "$evidence/golden-after.sha256"
printf 'native_regressions=PASS\n' >> "$evidence/manifest.txt"
printf 'Native regression evidence: %s\n' "$evidence"

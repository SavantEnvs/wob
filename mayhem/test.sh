#!/usr/bin/env bash
#
# mayhem/test.sh — RUN this repo's OWN functional test suite (already built by mayhem/build.sh).
# exit 0 = pass. EDIT per repo. PATCH-grade oracle: after an agent patches the source, the grader
# rebuilds (build.sh) then runs this. DELETE this file if the repo has no meaningful tests.
#
# IMPORTANT:
#  * Must assert BEHAVIOR/OUTPUT, not just exit status. The oracle has to check asserted values /
#    golden-output diffs / known-answer results — so a PATCH that "fixes" a bug by making the program
#    exit(0) (or any no-op) FAILS here. Running inputs and checking only "exit 0 / didn't crash" is
#    NOT a functional test (it's trivially reward-hackable) — use the project's real assertion suite.
#  * Do NOT build here — mayhem/build.sh already compiled the test suite (with the project's normal
#    flags). This script only RUNS the pre-built tests and reports counts. If the test runner is
#    missing, that's a build.sh bug — fail loudly rather than silently rebuilding.
#  * REQUIRED OUTPUT — a CTRF (https://ctrf.io) summary so Mayhem/the PATCH grader reads the counts:
#      - writes a CTRF JSON report to ${CTRF_REPORT:-$SRC/ctrf-report.json}, and
#      - prints a one-line `CTRF {...}` marker to stdout (same JSON, compact).
#    Only `results.summary` (with tests/passed/failed/pending/skipped/other) is required.
#    Use the emit_ctrf helper below; it computes tests = passed+failed+skipped and sets the exit
#    code (0 iff failed==0). Map your framework's output to passed/failed/skipped.
set -uo pipefail
[ -n "${SOURCE_DATE_EPOCH:-}" ] || unset SOURCE_DATE_EPOCH
: "${MAYHEM_JOBS:=$(nproc)}"   # build parallelism; env-overridable, falls back to nproc (use -j"$MAYHEM_JOBS")
cd "$SRC"

# emit_ctrf <tool> <passed> <failed> [skipped] [pending] [other]
# Writes a CTRF report (file + stdout `CTRF {...}` marker) and returns non-zero iff failed>0.
emit_ctrf() {
  local tool="$1" passed="$2" failed="$3" skipped="${4:-0}" pending="${5:-0}" other="${6:-0}"
  local tests=$(( passed + failed + skipped + pending + other ))
  cat > "${CTRF_REPORT:-$SRC/ctrf-report.json}" <<JSON
{
  "results": {
    "tool": { "name": "$tool" },
    "summary": {
      "tests": $tests,
      "passed": $passed,
      "failed": $failed,
      "pending": $pending,
      "skipped": $skipped,
      "other": $other
    }
  }
}
JSON
  printf 'CTRF {"results":{"tool":{"name":"%s"},"summary":{"tests":%d,"passed":%d,"failed":%d,"pending":%d,"skipped":%d,"other":%d}}}\n' \
    "$tool" "$tests" "$passed" "$failed" "$pending" "$skipped" "$other"
  [ "$failed" -eq 0 ]
}

# Two suites, both built by build.sh with the project's normal flags (build-test/):
#  1) upstream's cmocka unit tests (color parser, readline state machine) via `meson test`;
#  2) golden-output checks of the real wob binary path (main -> config -> stdin loop ->
#     rendering) through mayhem/wob_headless.c's in-process compositor: wob's own log lines
#     and the FNV-1a checksum of every frame the compositor receives must match.
B="$SRC/build-test"
expected_unit=$(ls "$SRC"/test/*_test.c | wc -l)   # upstream's cmocka suites (color, readline)
for f in "$B/wob-stdin" "$B/wob-config"; do
  [ -x "$f" ] || { echo "test.sh: missing $f (build.sh not run?)" >&2; emit_ctrf "wob" 0 1; exit 1; }
done

passed=0; failed=0
pass() { passed=$((passed+1)); echo "PASS: $1"; }
fail() { failed=$((failed+1)); echo "FAIL: $1"; }

# 1) upstream unit tests — parse meson's own summary, not the exit code
log=$(cd "$SRC" && meson test -C build-test --no-rebuild --print-errorlogs 2>&1); echo "$log" | tail -8
ok=$(echo "$log" | sed -n 's/^Ok:[[:space:]]*\([0-9]*\).*/\1/p')
bad=$(echo "$log" | sed -n 's/^Fail:[[:space:]]*\([0-9]*\).*/\1/p')
if [ -n "$ok" ] && [ "$ok" -ge "$expected_unit" ] && [ "$expected_unit" -ge 1 ]; then passed=$((passed+ok)); else fail "meson unit tests: Ok='$ok', expected $expected_unit"; fi
[ -n "$bad" ] && [ "$bad" -gt 0 ] && failed=$((failed+bad))

T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
export WOB_MOCK_TRACE=1

# check <name> <binary> <input-content> <expected-substring>...
# Runs the binary on the input and requires every expected substring in its stderr. The
# compositor thread's "mock:" lines and wob's own log lines are matched in order within each
# stream (the two threads' writes interleave arbitrarily, so not across streams).
check() {
  local name="$1" bin="$2" content="$3"; shift 3
  printf '%b' "$content" > "$T/in"
  local out; out=$("$B/$bin" -v "$T/in" 2>&1 | sed 's/\x1b\[[0-9;]*m//g')
  local mock; mock=$(echo "$out" | grep '^mock:')
  local logs; logs=$(echo "$out" | grep -v '^mock:')
  local e
  for e in "$@"; do
    case "$e" in
      mock:*) case "$mock" in *"$e"*) mock="${mock#*"$e"}" ;; *) fail "$name: expected '$e'"; echo "$out" | tail -15; return ;; esac ;;
      *)      case "$logs" in *"$e"*) logs="${logs#*"$e"}" ;; *) fail "$name: expected '$e'"; echo "$out" | tail -15; return ;; esac ;;
    esac
  done
  pass "$name"
}

check stdin-value wob-stdin '50\n' \
  'Received input { value = 50, style = <empty> }' \
  'Rendering { value = 50, bg = 101010FF, border = C0C0C0FF, bar = 20A020FF }' \
  'mock: frame 300x30 crc=d92eab05' 'Received EOF'
check stdin-style wob-stdin '25 muted\n' \
  'Received input { value = 25, style = muted }' \
  'Rendering { value = 25, bg = 032CFCFF, border = C0C0C0FF, bar = 7F7F7FFF }' \
  'mock: frame 300x30 crc=c0e9c205'
check stdin-overflow-wrap wob-stdin '150 x\n' \
  'Rendering { value = 50, bg = 000000FF, border = FFFFFFFF, bar = FF00FF80 }' \
  'mock: frame 300x30 crc=94c269e5'
check stdin-empty-and-full wob-stdin '0\n' 'mock: frame 300x30 crc=b02d2905'
check stdin-unknown-style wob-stdin '100 nosuch\n' \
  "Style named 'nosuch' not found, using the default one" \
  'mock: frame 300x30 crc=bb2b2905'
check stdin-invalid wob-stdin ' \nabc\n50\n' \
  "Invalid value received ' '" "Invalid value received 'abc'" \
  'Received input { value = 50, style = <empty> }' 'mock: frame 300x30 crc=d92eab05'
check stdin-multi wob-stdin '50\n25 muted\n150 x\n0\n' \
  'mock: frame 300x30 crc=d92eab05' 'mock: frame 300x30 crc=c0e9c205' \
  'mock: frame 300x30 crc=94c269e5' 'mock: frame 300x30 crc=b02d2905'
check config-output-match wob-config \
  'width=500\nheight=60\norientation=vertical\nbar_color=ff0000\n[style.muted]\nbar_color=00ff00\n[output.a]\nmatch=HEADLESS-1\nwidth=100\nheight=80\n' \
  'mock: frame 100x80 crc=f7cd7da5' \
  'Rendering { value = 25, bg = 000000FF, border = FFFFFFFF, bar = 00FF00FF }' \
  'mock: frame 100x80 crc=a7d34c45' 'mock: frame 100x80 crc=f7cd7da5'
check config-bad-color wob-config '[style.a]\nbar_color=zz\n' \
  'Bar color must be in RRGGBB[AA] format.' 'error at line 2'
check config-bad-geometry wob-config 'width=10\n' 'Invalid geometry: width is too small'

emit_ctrf "wob-meson+golden" "$passed" "$failed" 0

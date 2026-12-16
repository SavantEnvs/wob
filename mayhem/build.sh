#!/usr/bin/env bash
#
# mayhem/build.sh — build this repo's fuzz harness(es). EDIT per repo.
#
# Runs inside the commit image (mayhem/Dockerfile) as `mayhem` in /mayhem. The base image
# (ghcr.io/savantenvs/base) already exports the build contract — use these, don't redefine:
#   CC, CXX             stock clang / clang++
#   LIB_FUZZING_ENGINE  -fsanitize=fuzzer   (link into each harness that has a LLVMFuzzer entry)
#   SANITIZER_FLAGS     -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer
#                       (ASan + UBSan, both set to HALT — so Mayhem catches memory AND UB defects)
#   DEBUG_FLAGS         -g -gdwarf-3   (DWARF debug info — always on for fuzz/standalone builds,
#                       independent of the sanitizer off-switch; DWARF version must be < 4)
#   RUST_DEBUG_FLAGS    -C debuginfo=2 -C force-frame-pointers=yes -C llvm-args=-gdwarf-3
#                       (thread through RUSTFLAGS on every cargo-fuzz build)
#   GO_DEBUG_FLAGS      -gcflags=all=-N -l
#                       (thread through go build / go-fuzz-build so the linked ELF keeps symbols)
#   SRC                 /mayhem (the repo source)
#
# Contract: build EVERYTHING here — one runnable binary per fuzz harness, AND the project's test
# suite (so mayhem/test.sh only has to RUN it, never compile). Keep it ADDITIVE (build upstream as
# upstream documents; don't edit upstream files). IMPORTANT: build the PROJECT ITSELF with
# $SANITIZER_FLAGS and $DEBUG_FLAGS (not just the harness) so the fuzzed code is instrumented
# AND carries DWARF < 4 symbols — otherwise ASan/UBSan only see the harness, not the library
# you're trying to find bugs in, and backtraces won't resolve project source lines. Build the TEST
# suite with the project's NORMAL flags (a clean, independent build) so test.sh stays an honest
# functional oracle and won't false-fail on benign UB. Leave the test binary/runner where test.sh
# expects it.
set -euo pipefail

# clang rejects SOURCE_DATE_EPOCH='' (empty) — it must be unset or a valid integer.
[ -n "${SOURCE_DATE_EPOCH:-}" ] || unset SOURCE_DATE_EPOCH

# Build knobs come from the ENVIRONMENT (overridable), with sane defaults — no if-statements,
# just parameter-expansion fallbacks. Default sanitizers are the base's ASan+UBSan (halting); override
# per build via the Dockerfile's `--build-arg SANITIZER_FLAGS="..."`.
# NB: SANITIZER_FLAGS uses `=` (no colon) on purpose — `=` only fills when the var is UNSET, so an
# explicit EMPTY value (`--build-arg SANITIZER_FLAGS=`) is honored and builds with NO sanitizers
# (useful when you want the program's natural crash / full backtrace, not an ASan report). The other
# knobs use `:=` (default on empty too). MAYHEM_JOBS sets build parallelism (falls back to nproc).
: "${SANITIZER_FLAGS=-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer}"
# DEBUG_FLAGS carries DWARF debug info INDEPENDENTLY of the sanitizer off-switch (so an empty
# SANITIZER_FLAGS still yields DWARF symbols). DWARF MUST be < 4 (Mayhem triage can't read >=4); clang-19's
# plain `-g` emits DWARF-5, so `-gdwarf-3` is explicit. Apply $DEBUG_FLAGS to the fuzz/harness/standalone
# builds (NOT the test/oracle build). Rust/Go carry the same intent via their language flags below.
: "${DEBUG_FLAGS:=-g -gdwarf-3}"
: "${RUST_DEBUG_FLAGS:=-C debuginfo=2 -C force-frame-pointers=yes -C llvm-args=-gdwarf-3}"
: "${GO_DEBUG_FLAGS:=-gcflags=all=-N -l}"
: "${CC:=clang}" ; : "${CXX:=clang++}" ; : "${LIB_FUZZING_ENGINE:=-fsanitize=fuzzer}"
: "${MAYHEM_JOBS:=$(nproc)}"
# COVERAGE_FLAGS: empty by default → no effect on the normal oracle build. Set it via the Dockerfile's
# `--build-arg COVERAGE_FLAGS="-fprofile-instr-generate -fcoverage-mapping"` to instrument the TEST
# build for source-coverage measurement (how much of the project the test suite actually exercises —
# a quality signal for the oracle; complements the anti-reward-hack sabotage check). APPEND it to the
# test build's compile+link flags in step 3 (NOT the fuzz build); after `test.sh` runs, merge with
# `llvm-profdata` and report with `llvm-cov`. Empty value is honored (`=`, not `:=`).
: "${COVERAGE_FLAGS=}"
export SANITIZER_FLAGS DEBUG_FLAGS RUST_DEBUG_FLAGS GO_DEBUG_FLAGS CC CXX LIB_FUZZING_ENGINE MAYHEM_JOBS COVERAGE_FLAGS

cd "$SRC"

# wob is a small meson project. Two independent build trees (both matched by upstream's
# `/build*` .gitignore entry, so `git clean -ffdX` removes them):
#   build-fuzz/  wob built with $SANITIZER_FLAGS + SanCov + DWARF 3, plus the two harnesses
#   build-test/  wob + upstream's cmocka unit tests + the harnesses with NORMAL flags (oracle)
# `meson setup --reconfigure` makes a re-run on an already-built tree work offline.

PKGS="wayland-client wayland-server inih"
LAYER_XML="$SRC/protocols/wlr-layer-shell-unstable-v1.xml"

# build_tree <dir> <cflags> <ldflags> <extra meson args...>
build_tree() {
  local dir="$1" cflags="$2" ldflags="$3"; shift 3
  local reconf=()
  [ -f "$dir/build.ninja" ] && reconf=(--reconfigure)
  meson setup "${reconf[@]}" "$dir" "$SRC" \
    -Dman-pages=disabled -Dsystemd-unit-files=disabled -Dwerror=false \
    -Db_lundef=false -Dbuildtype=plain \
    -Dc_args="$cflags" -Dc_link_args="$ldflags" "$@"
  ninja -C "$dir" -j"$MAYHEM_JOBS"
}

# link_harnesses <dir> <cflags> <ldflags> <extra objects...>
# Links wob's own objects (everything but main) + main.c renamed to wob_main + the
# in-process compositor (mayhem/wob_headless.c) into <dir>/wob-stdin and <dir>/wob-config.
link_harnesses() {
  local dir="$1" cflags="$2" ldflags="$3"; shift 3
  wayland-scanner server-header "$LAYER_XML" "$dir/wlr-layer-shell-unstable-v1-server-protocol.h"
  local objs=()
  for o in "$dir"/wob.p/*.o; do
    case "$o" in */src_main.c.o) ;; *) objs+=("$o") ;; esac
  done
  # shellcheck disable=SC2086
  $CC $cflags -D_POSIX_C_SOURCE=200809L -I"$dir" -I"$SRC/src" -Dmain=wob_main \
    -c "$SRC/src/main.c" -o "$dir/wob_main.o"
  for mode in stdin config; do
    local up; up=$(echo "$mode" | tr a-z A-Z)
    # shellcheck disable=SC2086
    $CC $cflags -DWOB_HEADLESS_$up -I"$dir" $(pkg-config --cflags $PKGS) \
      -c "$SRC/mayhem/wob_headless.c" -o "$dir/wob_headless_$mode.o"
    # shellcheck disable=SC2086
    $CC $cflags $ldflags "$dir/wob_headless_$mode.o" "$dir/wob_main.o" "${objs[@]}" "$@" \
      $(pkg-config --libs $PKGS) -lrt -lm -o "$dir/wob-$mode"
  done
}

# 1) Sanitized fuzz build. -fsanitize=fuzzer-no-link puts SanCov edges on wob's own code
#    (the harnesses are file-input targets, so no libFuzzer runtime is linked).
#    UBSan's shift-base check is relaxed (only when UBSan is on): src/color.c packs every
#    colour as `(alpha << 24) + ...` on int, which is "UB" for any alpha >= 128 — i.e. for
#    every rendered frame — so it would halt on every input. ASan and the rest of UBSan
#    stay halting.
RELAX=""
case "$SANITIZER_FLAGS" in *undefined*) RELAX="-fno-sanitize=shift-base" ;; esac
FUZZ_CFLAGS="$SANITIZER_FLAGS $RELAX -fsanitize=fuzzer-no-link $DEBUG_FLAGS"
FUZZ_LDFLAGS="$SANITIZER_FLAGS $RELAX -fsanitize=fuzzer-no-link $DEBUG_FLAGS"
build_tree build-fuzz "$FUZZ_CFLAGS" "$FUZZ_LDFLAGS" -Dtests=disabled -Dseccomp=disabled
# shellcheck disable=SC2086
$CC $SANITIZER_FLAGS $DEBUG_FLAGS -c "$SRC/mayhem/lsan_off.c" -o build-fuzz/lsan_off.o
link_harnesses build-fuzz "$FUZZ_CFLAGS" "$FUZZ_LDFLAGS" build-fuzz/lsan_off.o

# 2) Oracle build with the project's normal flags: upstream's cmocka tests + the
#    harnesses (used by test.sh for golden-output checks of the real wob loop).
build_tree build-test "-O2 $COVERAGE_FLAGS" "$COVERAGE_FLAGS" -Dtests=enabled -Dseccomp=disabled
link_harnesses build-test "-O2 $COVERAGE_FLAGS" "$COVERAGE_FLAGS"

# upstream's unit tests are test/<name>_test.c (readline_test only exists since 094d57ac3f)
unit_tests=()
for t in test/*_test.c; do unit_tests+=("build-test/$(basename "$t" .c)"); done
for f in build-fuzz/wob-stdin build-fuzz/wob-config build-test/wob-stdin build-test/wob-config \
         "${unit_tests[@]}"; do
  [ -x "$f" ] || { echo "missing $f" >&2; exit 1; }
done
echo "build.sh: OK"

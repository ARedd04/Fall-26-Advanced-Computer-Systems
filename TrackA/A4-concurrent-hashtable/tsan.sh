#!/usr/bin/env bash
# tsan.sh - ThreadSanitizer run of the stress test. Works on any Linux box with g++ or
# clang++ (and on this machine's WSL1 Ubuntu, called by race_check.ps1).
#
#   bash tsan.sh [out_dir]          # default out_dir: data/raw/race
#   CXX=clang++ bash tsan.sh
#
# On Linux "srw" falls back to std::shared_mutex (SRWLOCK is Windows-only); the locking
# protocol under test (which lock guards what, and when) is identical.
#
# Three runs, written to <out_dir>/tsan_*.txt plus a one-line-per-run tsan_summary.txt:
#   correct(_S1024)    every correct variant, all tests  -> expect 0 TSan warnings
#   bug_racy_size      size counter updated after unlock -> expect a data-race report
#   bug_check_then_act find(), unlock, then link         -> expect NO TSan report: every
#                      access is locked, so it is an atomicity violation, not a data race.
#                      Only the stress test's exactly-once "race" test catches it.
set -u
cd "$(dirname "$0")"
OUT=${1:-data/raw/race}
CXX=${CXX:-g++}
mkdir -p "$OUT" bin
BIN=bin/stress_tsan_linux
THREADS=${THREADS:-4}
OPS=${OPS:-20000}

echo "compiler: $($CXX --version | head -1)" > "$OUT/tsan_summary.txt"
echo "kernel: $(uname -r)" >> "$OUT/tsan_summary.txt"
if ! $CXX -std=c++17 -O1 -g -fno-omit-frame-pointer -fsanitize=thread -pthread src/stress.cpp -o "$BIN" \
        > "$OUT/tsan_build.txt" 2>&1; then
    echo "BUILD FAILED (see tsan_build.txt)" | tee -a "$OUT/tsan_summary.txt"
    exit 1
fi

run() {  # name, tsan_options, stress args...
    local name=$1 opts=$2; shift 2
    local log="$OUT/tsan_$name.txt"
    TSAN_OPTIONS="halt_on_error=0 second_deadlock_stack=1 $opts" "./$BIN" --threads "$THREADS" --ops "$OPS" "$@" > "$log" 2>&1
    local code=$?
    local warnings
    warnings=$(grep -c "WARNING: ThreadSanitizer" "$log")
    local races
    races=$(grep -c "WARNING: ThreadSanitizer: data race" "$log")
    local stress
    stress=$(grep "^summary:" "$log" | head -1)
    local caught
    caught=$(grep -c "^CAUGHT" "$log")
    echo "$name: exit=$code tsan_warnings=$warnings data_races=$races stress_caught=$caught | $stress" | tee -a "$OUT/tsan_summary.txt"
}

# TSan's lock-order (deadlock) detector tracks at most 64 locks held by one thread, and
# the all-stripe operations of the 1024-stripe variant hold 1024; that variant runs with
# the detector off (data-race detection stays on). All others run with it on.
run correct            "detect_deadlocks=1" --no-bugs --skip S1024
run correct_S1024      "detect_deadlocks=0" --no-bugs --only S1024
run bug_racy_size      "detect_deadlocks=1" --bugs-only --only racy_size
run bug_check_then_act "detect_deadlocks=1" --bugs-only --only check_then_act
# A TSan "fatal" error (e.g. unsupported memory layout) shows up in the logs, not as warnings:
grep -h "FATAL: ThreadSanitizer" "$OUT"/tsan_*.txt | sort -u | sed 's/^/fatal: /' | tee -a "$OUT/tsan_summary.txt"
exit 0

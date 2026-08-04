#!/bin/sh
# A/B benchmark: this working tree against another git revision.
#
#   ./test/bench.sh --ref main
#   make bench-compare REF=main
#
# Builds test/bench.c with identical flags against the reference revision's
# src/ and the working tree's src/, then reports two metrics per scenario:
#
#   * callgrind instruction counts, the primary metric. They are deterministic,
#     while wall clock varies by a few percent between identical runs.
#   * wall clock, next to an A/A control that times the reference binary twice.
#     A delta within the control's spread is noise.
#
# Before timing, scenarios with a pure ASCII corpus must produce identical
# scores and positions on both revisions.
set -eu

ref=main
reps=10
passes=4
scenario=
do_icount=1
do_wall=1
csv=0

usage() {
  cat <<'EOF'
usage: test/bench.sh [options]
  --ref REF        revision to compare against (default: main)
  --reps N         interleaved wall clock samples, min of N (default: 10)
  --passes M       corpus passes inside one sample (default: 4)
  --scenario NAME  restrict to a single scenario
  --icount-only    skip the wall clock pass
  --wall-only      skip the callgrind pass
  --csv            machine readable output
EOF
}

while [ $# -gt 0 ]; do
  case "$1" in
  --ref) ref="$2"; shift 2 ;;
  --reps) reps="$2"; shift 2 ;;
  --passes) passes="$2"; shift 2 ;;
  --scenario) scenario="$2"; shift 2 ;;
  --icount-only) do_wall=0; shift ;;
  --wall-only) do_icount=0; shift ;;
  --csv) csv=1; shift ;;
  -h | --help) usage; exit 0 ;;
  *) echo "bench.sh: unknown option $1" >&2; usage; exit 2 ;;
  esac
done

root=$(git rev-parse --show-toplevel)
CC="${CC:-cc}"
# Matches the Makefile's CFLAGS, plus -O3.
FLAGS="-O3 -Wall -fpic -std=gnu99 -fvisibility=hidden"

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT INT TERM

if ! git -C "$root" rev-parse --verify --quiet "$ref^{commit}" >/dev/null; then
  echo "bench.sh: no such revision: $ref" >&2
  exit 2
fi
refsha=$(git -C "$root" rev-parse --short "$ref")

if ! git -C "$root" cat-file -e "$ref:src" 2>/dev/null; then
  echo "bench.sh: $ref has no src/ directory" >&2
  exit 2
fi

# git archive reads only the object store, so a dirty working tree is fine.
mkdir -p "$tmp/ref"
git -C "$root" archive "$ref" src | tar -x -C "$tmp/ref"

echo "building $ref ($refsha) and the working tree with $CC..." >&2
$CC $FLAGS -I"$tmp/ref/src" "$tmp/ref/src"/*.c "$root/test/bench.c" \
  -o "$tmp/bench-ref"
$CC $FLAGS -I"$root/src" "$root/src"/*.c "$root/test/bench.c" \
  -o "$tmp/bench-cur"

sel=""
if [ -n "$scenario" ]; then
  sel="--scenario $scenario"
fi

# ------------------------------------------------------------------ gate ----
# Different results on ASCII input mean the timings are not comparable.
# shellcheck disable=SC2086
"$tmp/bench-ref" --checksum $sel >"$tmp/ck-ref"
# shellcheck disable=SC2086
"$tmp/bench-cur" --checksum $sel >"$tmp/ck-cur"

fail=0
echo "" >&2
printf 'correctness gate (%s -> working tree)\n' "$refsha" >&2
while IFS=, read -r name ops hash comparable; do
  chash=$(awk -F, -v n="$name" '$1==n{print $3}' "$tmp/ck-cur")
  ccmp=$(awk -F, -v n="$name" '$1==n{print $4}' "$tmp/ck-cur")
  if [ -z "$chash" ]; then
    printf '  %-14s MISSING on the working tree side\n' "$name" >&2
    fail=1
  elif [ "$comparable" = 1 ] && [ "$ccmp" = 1 ]; then
    if [ "$hash" = "$chash" ]; then
      printf '  %-14s identical  (%s results)\n' "$name" "$ops" >&2
    else
      printf '  %-14s MISMATCH   %s vs %s\n' "$name" "$hash" "$chash" >&2
      fail=1
    fi
  else
    printf '  %-14s differs    (expected: non ASCII corpus)\n' "$name" >&2
  fi
done <"$tmp/ck-ref"

if [ "$fail" -ne 0 ]; then
  echo "" >&2
  echo "bench.sh: the two revisions disagree on ASCII input; refusing to" >&2
  echo "report timings, because they would not be measuring the same work." >&2
  exit 1
fi

scenarios=$("$tmp/bench-cur" --list | awk '{print $1}' | tr '\n' ' ')
if [ -n "$scenario" ]; then
  scenarios="$scenario"
fi

# ---------------------------------------------------------------- icount ----
if [ "$do_icount" = 1 ] && ! command -v valgrind >/dev/null 2>&1; then
  echo "" >&2
  echo "bench.sh: valgrind not found, skipping instruction counts" >&2
  do_icount=0
fi

collected() {
  # $1 binary, rest args. Callgrind prints "Collected : N" on stderr.
  valgrind --tool=callgrind --callgrind-out-file=/dev/null "$@" 2>&1 >/dev/null |
    sed -n 's/.*Collected *: *\([0-9]*\).*/\1/p'
}

if [ "$do_icount" = 1 ]; then
  echo "" >&2
  echo "counting instructions (callgrind, one pass per scenario)..." >&2
  : >"$tmp/icount"
  for s in $scenarios; do
    # Subtract a setup-only run so only the matching work is counted.
    ro=$(collected "$tmp/bench-ref" --scenario "$s" --reps 1)
    rs=$(collected "$tmp/bench-ref" --scenario "$s" --setup-only)
    co=$(collected "$tmp/bench-cur" --scenario "$s" --reps 1)
    cs=$(collected "$tmp/bench-cur" --scenario "$s" --setup-only)
    echo "$s $((ro - rs)) $((co - cs))" >>"$tmp/icount"
    printf '  %-14s done\n' "$s" >&2
  done
fi

# ------------------------------------------------------------------ wall ----
if [ "$do_wall" = 1 ]; then
  echo "" >&2
  printf 'timing (interleaved, min of %s)...\n' "$reps" >&2
  : >"$tmp/w-ref"
  : >"$tmp/w-cur"
  : >"$tmp/w-aa"
  i=0
  while [ "$i" -lt "$reps" ]; do
    # The second ref run is the A/A control.
    # shellcheck disable=SC2086
    "$tmp/bench-ref" --csv --reps "$passes" $sel >>"$tmp/w-ref"
    # shellcheck disable=SC2086
    "$tmp/bench-cur" --csv --reps "$passes" $sel >>"$tmp/w-cur"
    # shellcheck disable=SC2086
    "$tmp/bench-ref" --csv --reps "$passes" $sel >>"$tmp/w-aa"
    i=$((i + 1))
  done
fi

# ---------------------------------------------------------------- report ----
echo ""
awk -v ref="$ref" -v refsha="$refsha" -v icount="$tmp/icount" \
    -v wref="$tmp/w-ref" -v wcur="$tmp/w-cur" -v waa="$tmp/w-aa" \
    -v doi="$do_icount" -v dow="$do_wall" -v csv="$csv" -v order="$scenarios" '
function pct(a, b) { return a > 0 ? (b - a) / a * 100 : 0 }
function minof(file, key,   line, f, n, v) {
  n = ""
  while ((getline line < file) > 0) {
    split(line, f, ",")
    if (f[1] != key) continue
    v = f[3] + 0
    if (n == "" || v < n) n = v
  }
  close(file)
  return n == "" ? 0 : n
}
BEGIN {
  ns = split(order, S, " ")
  if (doi) {
    while ((getline line < icount) > 0) {
      split(line, f, " "); IR[f[1]] = f[2] + 0; IC[f[1]] = f[3] + 0
    }
    close(icount)
  }
  if (csv) {
    print "scenario,ref_instructions,cur_instructions,instruction_delta_pct,ref_ms,cur_ms,wall_delta_pct,aa_control_pct"
  } else {
    printf "%s (%s)  ->  working tree\n\n", ref, refsha
    printf "%-14s", "scenario"
    if (doi) printf " %16s %16s %9s", "ref instr", "cur instr", "delta"
    if (dow) printf " %10s %10s %9s %9s", "ref ms", "cur ms", "delta", "A/A"
    printf "\n"
    printf "%-14s", "--------------"
    if (doi) printf " %16s %16s %9s", "----------------", "----------------", "---------"
    if (dow) printf " %10s %10s %9s %9s", "----------", "----------", "---------", "---------"
    printf "\n"
  }
  ti_r = 0; ti_c = 0; tw_r = 0; tw_c = 0
  for (i = 1; i <= ns; i++) {
    s = S[i]
    ir = IR[s]; ic = IC[s]
    wr = dow ? minof(wref, s) : 0
    wc = dow ? minof(wcur, s) : 0
    wa = dow ? minof(waa, s) : 0
    ti_r += ir; ti_c += ic; tw_r += wr; tw_c += wc
    if (csv) {
      printf "%s,%d,%d,%.2f,%.2f,%.2f,%.2f,%.2f\n", s, ir, ic, pct(ir, ic), wr, wc, pct(wr, wc), pct(wr, wa)
      continue
    }
    printf "%-14s", s
    if (doi) printf " %16d %16d %+8.2f%%", ir, ic, pct(ir, ic)
    if (dow) printf " %10.1f %10.1f %+8.2f%% %+8.2f%%", wr, wc, pct(wr, wc), pct(wr, wa)
    printf "\n"
  }
  if (csv) exit
  printf "%-14s", "--------------"
  if (doi) printf " %16s %16s %9s", "----------------", "----------------", "---------"
  if (dow) printf " %10s %10s %9s %9s", "----------", "----------", "---------", "---------"
  printf "\n"
  printf "%-14s", "total"
  if (doi) printf " %16d %16d %+8.2f%%", ti_r, ti_c, pct(ti_r, ti_c)
  if (dow) printf " %10.1f %10.1f %+8.2f%%", tw_r, tw_c, pct(tw_r, tw_c)
  printf "\n\n"
  if (doi) print "instructions: deterministic, setup subtracted. Trust this number."
  if (dow) print "A/A: the ref binary timed twice. A wall clock delta of that size or"
  if (dow) print "     smaller is noise."
}'

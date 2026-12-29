#!/bin/sh
# Checks ipcbench against cyclictest on Linux: runs both in turn with the same
# period, priority and CPU, and prints their wake-up latencies side by side.
# Needs root and cyclictest (package rt-tests).

usage() {
  echo "usage: $0 [-b IPCBENCH] [-i PERIOD_US] [-D SECONDS] [-r ROUNDS]" \
    "[-a CPU] [-p PRIO]" >&2
  exit 2
}

bench=./build/ipcbench
period=1000
seconds=20
rounds=3
cpu=1
prio=80
while getopts b:i:D:r:a:p: option; do
  case $option in
    b) bench=$OPTARG ;;
    i) period=$OPTARG ;;
    D) seconds=$OPTARG ;;
    r) rounds=$OPTARG ;;
    a) cpu=$OPTARG ;;
    p) prio=$OPTARG ;;
    *) usage ;;
  esac
done
shift $((OPTIND - 1))
[ $# -eq 0 ] || usage

if [ "$(id -u)" -ne 0 ]; then
  echo "must run as root, or neither gets a real-time priority" >&2
  exit 1
fi
if ! command -v cyclictest >/dev/null; then
  echo "cyclictest not found; install the rt-tests package" >&2
  exit 1
fi
if [ ! -x "$bench" ]; then
  echo "$bench not found; build it or pass -b" >&2
  exit 1
fi

work=$(mktemp -d) || exit 1
trap 'rm -rf "$work"' EXIT
trap 'exit 1' INT TERM

# Both print: count p50 p99 p99.9 max, in microseconds.
run_cyclictest() {
  # One histogram bin per microsecond, up to 100 ms.
  cyclictest -q -m -p "$prio" -i "$period" -t 1 -a "$cpu" -D "${seconds}s" \
    -h 100000 >"$work/cyclictest" 2>&1 || return 1
  awk '
    /^# Max Latencies:/ { max = $4 + 0 }
    /^# Histogram Overflows:/ { total += $4 }
    /^[0-9]+[ \t]+[0-9]+/ && $2 > 0 {
      value[++n] = $1 + 0; count[n] = $2; total += $2
    }
    function percentile(percent,    i, seen) {
      for (i = 1; i <= n; i++) {
        seen += count[i]
        if (seen >= total * percent / 100) return value[i]
      }
      return max
    }
    END {
      if (!total) exit 1
      print total, percentile(50), percentile(99), percentile(99.9), max
    }' "$work/cyclictest"
}

run_ipcbench() {
  "$bench" --scopes timer --timers nanosleep --periods "$period" \
    --prio "$prio" --cpus "$cpu,$cpu" --duration "$seconds" \
    --csv "$work/csv" >"$work/ipcbench" 2>&1 || return 1
  # Without a real-time priority the two cannot be compared.
  awk -F, '
    $8 == "wake" && $10 == 1 {
      print $11, $14 / 1000, $15 / 1000, $16 / 1000, $18 / 1000
      found = 1
    }
    END { exit !found }' "$work/csv"
}

date
uname -srvm
echo "period $period us, $seconds s per run, CPU $cpu, priority $prio;" \
  "times in microseconds"
echo
printf '%-5s %-10s %8s %9s %9s %9s %9s\n' \
  round tool count p50 p99 p99.9 max
late=0
round=1
while [ "$round" -le "$rounds" ]; do
  # Swap who goes first, so that drift hits both alike.
  if [ $((round % 2)) -eq 1 ]; then
    order="cyclictest ipcbench"
  else
    order="ipcbench cyclictest"
  fi
  for tool in $order; do
    if ! line=$("run_$tool"); then
      echo "$tool failed:" >&2
      cat "$work/$tool" >&2
      exit 1
    fi
    echo "$tool $line" >>"$work/all"
    # shellcheck disable=SC2086
    set -- $line
    # Allows 1 % for start-up.
    [ $(($1 * 100)) -ge $((seconds * 1000000 / period * 99)) ] || late=1
    printf '%-5s %-10s %8d %9.1f %9.1f %9.1f %9.1f\n' "$round" "$tool" "$@"
  done
  round=$((round + 1))
done

echo
awk '
  { n[$1]++; p50[$1] += $3; p99[$1] += $4; if ($6 > max[$1]) max[$1] = $6 }
  END {
    printf "%-16s %9s %9s %9s\n", "all rounds", "mean p50", "mean p99", "max"
    split("cyclictest ipcbench", tools, " ")
    for (i = 1; i <= 2; i++) {
      t = tools[i]
      printf "%-16s %9.1f %9.1f %9.1f\n", t, p50[t] / n[t], p99[t] / n[t],
             max[t]
    }
  }' "$work/all"
echo
echo "The tools agree if their p50 and p99 differ no more than one tool's own"
echo "rounds do. Rare events decide max; compare it only over long runs."
if [ "$late" -eq 1 ]; then
  echo
  echo "WARNING: some cycles were skipped, because wake-ups came later than the"
  echo "next period. The tools count such cycles differently, so these numbers"
  echo "cannot be compared. Use a longer period (-i)."
fi

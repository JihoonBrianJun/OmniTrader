#!/bin/bash
# The cross-venue trader and its two listeners, as one unit.
#   ./cross.sh start dry | start live | stop | status | log
cd "$(dirname "$0")" || exit 1
RUN=logs/cross/run
STRATEGY=${STRATEGY:-config/cross/strategy0.json}
mkdir -p "$RUN"

pid_of() {   # the pid in $RUN/$1.pid, if that process is still ours
    local pid; pid=$(cat "$RUN/$1.pid" 2>/dev/null) || return 1
    ps -p "$pid" -o command= 2>/dev/null | grep -q "build/$2" && echo "$pid"
}

launch() {   # name binary config...
    local name=$1 binary=$2; shift 2
    nohup "build/$binary" "$@" >"$RUN/$name.out" 2>&1 &
    echo $! >"$RUN/$name.pid"
}

stop_all() {
    local pid
    # The trader first: it needs the listeners to see its last hedges through.
    if pid=$(pid_of trader cross_trader); then
        echo "stopping the trader (pulls its quotes, finishes its hedges)..."
        kill -INT "$pid"
        while ps -p "$pid" >/dev/null; do sleep 0.2; done
        tail -1 "$RUN/trader.out"
    fi
    for venue in binance bithumb; do
        pid=$(pid_of "listener_$venue" listener) && kill "$pid"
    done
    rm -f "$RUN"/*.pid
}

case "$1" in
start)
    mode=$2
    [[ $mode == dry || $mode == live ]] || { echo "usage: $0 start dry|live"; exit 1; }
    [[ -x build/cross_trader ]] || { echo "build it first: bash build.sh"; exit 1; }
    if pid_of trader cross_trader >/dev/null; then echo "already running; $0 stop first"; exit 1; fi
    if [[ $mode == live ]]; then
        grep -A1 '"maker_product"\|"unit_krw"' "$STRATEGY" | grep 'product\|unit_krw'
        read -rp "This sends REAL orders. Type 'live' to go on: " answer
        [[ $answer == live ]] || { echo "not started"; exit 1; }
    fi
    stop_all
    for venue in binance bithumb; do launch "listener_$venue" listener "config/cross/listener_$venue.json"; done
    sleep 2
    launch trader cross_trader "config/cross/trader_$mode.json" "$STRATEGY"
    sleep 2
    grep "cross_trader\]\|rror" "$RUN/trader.out"
    pid_of trader cross_trader >/dev/null || { echo "the trader did not start"; stop_all; exit 1; }
    ;;
stop) stop_all ;;
status)
    for p in "listener_binance listener" "listener_bithumb listener" "trader cross_trader"; do
        set -- $p; echo "$1: $(pid_of "$1" "$2" || echo not running)"
    done
    file=$(ls -t logs/cross/*/*/status.json 2>/dev/null | head -1)
    [[ -n $file ]] && echo "$file" && python3 - "$file" <<'PY'
import json, sys, time
s = json.load(open(sys.argv[1])); d = s["day"]
print(f"{s['mode']} {s['state']} {s['halt_reason']} (updated {time.time() - s['ts_ms'] / 1000:.0f} s ago)")
print(f"today: {d['net_krw']:+,.0f} KRW after rebate, {d['cash_krw']:+,.0f} before; {d['fills']} fills")
for p in s["pairs"]:
    print(f"{p['maker_product']}: perp {p['perp']:g} spot {p['spot']:g}, {p['pause'] or 'quoting'}, "
          f"premium {p['premium_bp']:+.1f} bp from fair, bid {p['bid']} ask {p['ask']}")
PY
    ;;
log) tail -f "$(ls -t logs/cross/*/*/cross_trader.log | head -1)" ;;
*) sed -n 2,4p "$0" ;;
esac

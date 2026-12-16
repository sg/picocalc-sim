#!/bin/sh
# Runs tests/battery, which prints the battery level the keyboard controller reports once a second
# for 6 s, with the level held, running down, charging, and running down across a restart, and
# fails unless each moves as --battery-life says. Unthrottled, as the level follows emulated time.
#   ci/battery-test.sh PICOCALC_SIM UF2
set -u
picocalc_sim=$1
uf2=$2
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
fail=

# Prints the levels the firmware reported, in order, one run after another.
levels() {
    PICOCALC_SIM_STOP_AT_MS=${STOP_MS:-8000} timeout 120 env ${RESTART_MS:+PICOCALC_SIM_RESTART_AT_MS=$RESTART_MS} \
        "$picocalc_sim" --headless --unthrottled --console --flash none --no-card --board pico2 "$@" "$uf2" \
        2>"$work/err.log" | tr -d '\r' | sed -n 's/^BATTERY [0-9]* s: \([0-9]*\)%.*/\1/p' | tr '\n' ' ' | sed 's/ $//'
}

# check NAME LEVELS AWK_CONDITION: the condition sees the levels as $1, $2 and so on, and NF.
check() {
    if echo "$2" | awk "{ exit !($3) }"; then
        echo "ok   $1 ($2)"
    else
        echo "FAIL $1: ${2:-no levels}"
        sed 's/^/    /' "$work/err.log" | tail -n 10
        fail=1
    fi
}

check "held at 50%" "$(levels --battery 50)" 'NF == 7 && $1 == 50 && $7 == 50'
# A full battery lasting a minute moves 100/60 % a second, 10% over the 6 s.
check "running down, a minute's life" "$(levels --battery 50 --battery-life 1)" \
    'NF == 7 && $1 <= 50 && $1 >= 48 && $7 >= 38 && $7 <= 41 && $7 < $1'
check "charging, a minute's life" "$(levels --battery 50 --battery-life 1 --charging)" \
    'NF == 7 && $1 >= 50 && $1 <= 52 && $7 >= 59 && $7 <= 62 && $7 > $1'
check "stops at empty" "$(levels --battery 3 --battery-life 1)" 'NF == 7 && $7 == 0'
# Restarted 3 s in, the second run's first reading carries on from where the first left off.
check "carried over a restart" "$(RESTART_MS=3000 STOP_MS=11000 levels --battery 50 --battery-life 1)" \
    'NF >= 10 && $4 >= 43 && $4 <= 46 && $5 <= 45 && $5 >= 42'

[ -z "$fail" ]

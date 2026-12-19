#!/bin/sh
# Runs tests/calls' build under the script's debug commands, and fails unless stepping over the call
# by which down() recurses stops after that call in the same frame, rather than where a deeper call
# returns to the same instruction first, and unless a breakpoint on isr_hardfault, which the ELF file
# gives no size, stops the fault there under that name.
#   ci/calls-test.sh PICOCALC_SIM pico2|pico ELF
# PICOCALC_SIM_ROM, if set, is the RP2040 boot ROM for the Pico build.
set -u
picocalc_sim=$1
board=$2
elf=$3
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
fail=

check() {
    if eval "$2"; then
        echo "ok   $board: $1"
    else
        echo "FAIL $board: $1"
        sed 's/^/    /' "$work/err.log" | tail -n 10
        fail=1
    fi
}

# The section of a dump for core 0, without the CRs the Windows build writes.
core0() {
    tr -d '\r' <"$work/$1" | sed -n '/^== Core 0/,/^== Core 1/p'
}
pc_of() {
    core0 "$1" | sed -n '1s/.* at \([0-9a-f]\{8\}\).*/\1/p'
}
sp_of() {
    core0 "$1" | sed -n 's/.* sp  *\([0-9a-f]\{8\}\).*/\1/p' | head -n 1
}
run() {
    timeout 60 "$picocalc_sim" --headless --flash none --no-card --board "$board" \
        ${PICOCALC_SIM_ROM:+--rom "$PICOCALC_SIM_ROM"} --script "$work/$1" "$elf" >"$work/out.log" 2>"$work/err.log"
}

# down() recurses through the BL at down+0xe in both builds; the first to reach it is down(3).
cat >"$work/over.pcs" <<EOF
debug break down+0xe
debug wait 3000
debug dump $work/at.txt
debug clear down+0xe
debug over 0
debug wait 3000
debug dump $work/over.txt
quit 0
EOF
run over.pcs
at=$(pc_of at.txt)
over=$(pc_of over.txt)
check "stepping over the recursive call at $at stopped at $over with sp $(sp_of over.txt), where it was $(sp_of at.txt) at the call" \
    '[ -n "$at" ] && [ "$over" = "$(printf %08x $((0x$at + 4)))" ] && [ "$(sp_of over.txt)" = "$(sp_of at.txt)" ]'

cat >"$work/label.pcs" <<EOF
debug break isr_hardfault
debug wait 5000
debug dump $work/label.txt
quit 0
EOF
run label.pcs
check "the fault stopped at isr_hardfault by that name: $(core0 label.txt | head -n 1)" \
    'core0 label.txt | head -n 1 | grep -q "at [0-9a-f]\{8\} (isr_hardfault)$"'

[ -z "$fail" ]

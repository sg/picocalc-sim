#!/bin/sh
# Runs tests/gdb's build under the script's debug commands, which do what the Debugger window does,
# and fails unless: watching leaves the machine running; a halt stops both cores and makes the
# window the debugger; reading memory leaves UART0's RX FIFO as it was and shows the SIO FIFO's read
# register as ??; a halt asked for while halted does not halt the run that follows; a breakpoint on
# count() stops there and a step moves on one instruction; breakpoints inside count(), at its return
# address and on an interrupt handler stop there too; writing release lets the firmware print it and
# reach its BKPT, which halts the machine; and once the window detaches, the BKPT raises a HardFault
# as it does with no debugger.
#   ci/debugger-test.sh PICOCALC_SIM pico2|pico ELF
# PICOCALC_SIM_ROM, if set, is the RP2040 boot ROM for the Pico build.
set -u
picocalc_sim=$1
board=$2
elf=$3
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
fail=
uart0=40070000
[ "$board" = pico ] && uart0=40034000

cat >"$work/run.pcs" <<EOF
wait 1500
debug dump $work/watch.txt
uart0 send hi
wait 300
debug halt
debug dump $work/halt.txt $uart0 16
debug dump $work/sio.txt d0000050 16
debug wait 3000
debug halt
debug run
wait 300
debug dump $work/again.txt
debug halt
debug wait 3000
debug break count
debug run
debug wait 3000
debug dump $work/bp.txt
debug clear count
debug over 0
debug dump $work/step.txt
debug break count+4
debug run
debug wait 3000
debug dump $work/mid.txt
debug clear pc
debug break lr
debug run
debug wait 3000
debug dump $work/ret.txt
debug clear pc
debug break alarm_pool_irq_handler
debug run
debug wait 3000
debug dump $work/irq.txt
debug clear pc
debug set release 7
debug run
debug wait 5000
debug dump $work/bkpt.txt
debug detach
wait 1000
quit 0
EOF

timeout 120 "$picocalc_sim" --headless --console --flash none --no-card --board "$board" --timeout 60 \
    ${PICOCALC_SIM_ROM:+--rom "$PICOCALC_SIM_ROM"} --script "$work/run.pcs" "$elf" >"$work/out.log" 2>"$work/err.log"
rc=$?

# The Windows build writes the dumps with CRLF line ends.
for f in watch.txt halt.txt sio.txt again.txt bp.txt step.txt mid.txt ret.txt irq.txt bkpt.txt; do
    [ -f "$work/$f" ] && tr -d '\r' <"$work/$f" >"$work/$f.lf" && mv "$work/$f.lf" "$work/$f"
done

check() {
    if ! eval "$2"; then
        echo "FAIL $board: $1"
        fail=1
    fi
}
# The line `after` lines below count()'s label in a dump's code.
count_line() {
    awk -v n="$2" '/<count>:$/ { at = NR + n } NR == at { print; exit }' "$work/$1"
}

if [ $rc -ne 0 ]; then
    echo "FAIL $board: the run ended with $rc"
    sed 's/^/    /' "$work/out.log" "$work/err.log"
    exit 1
fi
check "watching stopped the machine" 'sed -n 1p "$work/watch.txt" | grep -q ", running$" && grep -q "^window watching" "$work/watch.txt"'
check "halting did not stop both cores" 'sed -n 1p "$work/halt.txt" | grep -q ", halted" &&
    [ "$(grep -c "^== Core [01]: halted by the debugger" "$work/halt.txt")" -eq 2 ] &&
    grep -q "^window attached" "$work/halt.txt"'
check "UART0's RX FIFO did not hold the input sent" 'grep -q "^  RX FIFO: 2 of 32  -- 68 69$" "$work/halt.txt"'
check "memory at UART0's data register did not read the first byte" 'grep -q "^$uart0  68 " "$work/halt.txt"'
check "reading memory took a byte from UART0's RX FIFO" 'grep -q "^  RX FIFO: 2 of 32  -- 68 69$" "$work/sio.txt"'
check "running after a halt asked for while halted did not leave the machine running" \
    'sed -n 1p "$work/again.txt" | grep -q ", running$"'
check "the SIO FIFO's read register did not show as ??" 'grep -q "^d0000050  .. .. .. .. .. .. .. .. ?? ?? ?? ??" "$work/sio.txt"'
check "the breakpoint on count() did not stop core 0 there" 'sed -n 1p "$work/bp.txt" | grep -q "by core 0 at a breakpoint" &&
    count_line bp.txt 1 | grep -q "^=> "'
check "stepping did not move on to the second instruction of count()" 'count_line step.txt 2 | grep -q "^=> "'
# Translated code runs on while breakpoints are set, so these are stops it must not run past: one
# inside a block, a return reached through BX LR, and an interrupt handler's first instruction.
check "a breakpoint inside count() did not stop core 0 there" 'sed -n 1p "$work/mid.txt" | grep -q "by core 0 at a breakpoint" &&
    count_line mid.txt 3 | grep -q "^=> "'
lr=$(sed -n 's/.* lr  *\([0-9a-f]*\)  *pc .*/\1/p' "$work/bp.txt" | sed -n 1p)
check "a breakpoint at count()'s return address did not stop core 0 there" '[ -n "$lr" ] &&
    grep "^== Core 0: halted by the debugger at " "$work/ret.txt" | grep -q " at $(printf %08x $((0x$lr & ~1))) "'
check "a breakpoint on the alarm interrupt's handler did not stop there" 'grep -A1 "^ *<alarm_pool_irq_handler>:$" "$work/irq.txt" | grep -q "^=> "'
check "the firmware did not print the value written to release" 'tr -d "\r" <"$work/out.log" | grep -q "^GDB TEST RELEASED 7$"'
check "the BKPT did not halt the machine" 'sed -n 1p "$work/bkpt.txt" | grep -q "at a BKPT" &&
    grep "^=> " "$work/bkpt.txt" | sed -n 1p | grep -q "bkpt"'
check "after detaching, the BKPT did not raise a HardFault" 'grep -q "locked up\|HardFault" "$work/err.log"'

if [ -n "$fail" ]; then
    for f in out.log err.log watch.txt halt.txt sio.txt bp.txt step.txt mid.txt ret.txt irq.txt bkpt.txt; do
        echo "    --- $f"
        sed -n '1,60p' "$work/$f" 2>/dev/null | sed 's/^/    /'
    done
    exit 1
fi
echo "ok   $board: watch, halt, memory without side effects, breakpoints, step, BKPT and detach"

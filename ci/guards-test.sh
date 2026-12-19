#!/bin/sh
# Runs tests/guards's build under the script's stack overflow and null pointer stops, and fails
# unless: with both logging, the machine ends up exactly as it does without them; the stack stop
# reports the exception frame, each kind of instruction that lowers sp, the large frame and each
# core's deep calls that go below the stack, once for each overflow, and neither the deep call that
# stays inside the stack, the push that ends at its lowest address, a push far below it nor one on
# the process stack; an instruction that is stepped is reported too; the null pointer stop
# reports the two reads and the write, and none of the reads of the boot ROM that firmware may
# make; set to halt, each stops its core at the instruction, with the calls that led there; a UF2
# alone needs the stack's lowest address given, and is then reported the same; the stops go on
# after a restart; and the commands refuse what they cannot do.
#   ci/guards-test.sh PICOCALC_SIM pico2|pico ELF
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

run() {
    timeout 120 "$picocalc_sim" --headless --flash none --no-card --board "$board" \
        ${PICOCALC_SIM_ROM:+--rom "$PICOCALC_SIM_ROM"} --script "$work/$1" "${2:-$elf}" >"$work/out.log" 2>"$work/err.log"
}
# A file without the CRs the Windows build writes.
text() {
    tr -d '\r' <"$work/$1"
}

# The instructions that lower sp, in the order the firmware tries them, and how far below the
# stack's lowest address each goes; the Pico's core has only the first four.
forms="probe_push probe_sub probe_add_reg probe_mov"
depths="8 16 12 20"
if [ "$board" != pico ]; then
    forms="$forms probe_push_wide probe_str_back probe_strd_back probe_sub_wide probe_subw probe_sub_reg probe_vpush"
    depths="$depths 8 4 8 24 20 12 8"
fi
nforms=$(echo "$forms" | wc -w)

# With both stops logging, and with neither, to finished().
{
    echo "debug on stack-overflow log"
    echo "debug on null-pointer log"
    echo "debug break finished"
    echo "debug wait 60000"
    echo "debug stops"
    echo "debug events $work/events.txt"
    echo "debug dump $work/dump-on.txt"
    echo "quit 0"
} >"$work/log.pcs"
run log.pcs
cp "$work/err.log" "$work/log.txt"
{
    echo "debug break finished"
    echo "debug wait 60000"
    echo "debug events"
    echo "debug dump $work/dump-off.txt"
    echo "quit 0"
} >"$work/off.pcs"
run off.pcs
cp "$work/err.log" "$work/off.txt"
[ -f "$work/events.txt" ] || : >"$work/events.txt"
stack() {
    text events.txt | grep "stack overflowed"
}
check "the machine reached finished() with no stop set, and nothing was reported: $(text dump-off.txt | sed -n 's/^== Core 0: //p')" \
    'text dump-off.txt | grep -q "^== Core 0: .*(finished)$" && ! text off.txt | grep -q "overflowed\|null pointer"'
check "both stops logging left the machine as it is without them" 'cmp -s "$work/dump-on.txt" "$work/dump-off.txt"'
check "an exception's frame that goes below the stack is the first report: $(stack | sed -n 1p | cut -d' ' -f2-)" \
    'stack | sed -n 1p | grep -Eq "core 0.s stack overflowed: sp went to [0-9a-f]{8}, 16 bytes below its lowest address [0-9a-f]{8}, as exception [0-9]+ was taken$"'
probed() {
    stack | sed -n 's/.* by [0-9a-f]* (\(probe_[a-z_]*\)+0x[0-9a-f]*)$/\1/p'
}
found=$(probed | sed -n "1,${nforms}p" | tr '\n' ' ' | sed 's/ $//')
deep=$(stack | grep "(probe_" | sed -n "1,${nforms}p" | sed -n 's/.*, \([0-9]*\) bytes* below .*/\1/p' | tr '\n' ' ' | sed 's/ $//')
check "each of the $nforms kinds of instruction that lower sp is reported, with how far below it went: $found: $deep" \
    '[ "$found" = "$forms" ] && [ "$deep" = "$depths" ]'
check "a push that ends at the stack's lowest address is not reported" '! text events.txt | grep -q probe_push_one'
check "and after an overflow, sp put at that address has ended it, so that the next is reported as a new one" \
    '[ "$(probed | sed -n "$((nforms + 1)),\$p" | tr "\n" " ")" = "probe_edge probe_edge " ]'
check "nor is a push far below the stack, as on a stack placed elsewhere, nor one by a thread on the process stack" \
    '! text events.txt | grep -q "probe_far\|probe_psp"'
check "a frame larger than the stack is reported at the instruction that makes it: $(stack | grep "(big+" | cut -d' ' -f2-)" \
    'stack | grep -Eq "sp went to [0-9a-f]{8}, 1[0-9]{3} bytes below its lowest address [0-9a-f]{8}, by [0-9a-f]{8} \(big\+0x[0-9a-f]+\)$"'
check "calls that go too deep are reported once for each overflow, twice on core 0 and once on core 1" \
    '[ "$(stack | grep -c "^[0-9.]* core 0.s stack overflowed.* (descend)$")" = 2 ] &&
     [ "$(stack | grep -c "^[0-9.]* core 1.s stack overflowed.* (descend)$")" = 1 ]'
hits=$((nforms + 7))
check "which makes $hits reports, with how far below each core has been: $(text log.txt | sed -n 's/.*\] 1: //p')" \
    'text log.txt | grep -Eq "1: stack-overflow core 0 below [0-9a-f]{8} \(__StackBottom\), core 1 below [0-9a-f]{8} \(__StackOneBottom\), core 0 has been 1[78][0-9]{2} bytes below, core 1 has been 5[0-9]{2} bytes below; logs, $hits hits$" &&
     [ "$(stack | wc -l)" -eq "$hits" ]'
null() {
    text events.txt | grep "null pointer"
}
check "the null pointer stop reports the two reads and the write: $(null | cut -d' ' -f2- | tr '\n' ';')" \
    'null | sed -n 1p | grep -Eq "core 0 read 4 bytes at 00000008 through a null pointer: [0-9a-f]{8}, by [0-9a-f]{8} \(null_read\+0x[0-9a-f]+\)$" &&
     null | sed -n 2p | grep -Eq "core 0 read 1 byte at 00000000 through a null pointer: [0-9a-f]{2}, by [0-9a-f]{8} \(null_byte\+0x[0-9a-f]+\)$" &&
     null | sed -n 3p | grep -Eq "core 0 wrote 4 bytes at 00000004 through a null pointer: 00000001, by [0-9a-f]{8} \(null_write\+0x[0-9a-f]+\)$"'
check "and nothing else, so not the firmware's reads of the boot ROM's header or of the ROM past its first 4 KB" \
    '[ "$(null | wc -l)" -eq 3 ] && text log.txt | grep -q "2: null-pointer on any core or DMA; logs, 3 hits$"'

# Set to halt: core 1 stops at the push that took its sp below, then core 0 at each null pointer.
{
    echo "debug on stack-overflow core 1"
    echo "debug on null-pointer"
    echo "debug wait 60000"
    echo "debug dump $work/halt-stack.txt"
    echo "debug backtrace 1"
    echo "debug run"
    echo "debug wait 60000"
    echo "debug dump $work/halt-null.txt"
    echo "debug run"
    echo "debug wait 60000"
    echo "debug run"
    echo "debug wait 60000"
    echo "debug dump $work/halt-last.txt"
    echo "quit 0"
} >"$work/halt.pcs"
run halt.pcs
cp "$work/err.log" "$work/halt.txt"
for f in halt-stack.txt halt-null.txt halt-last.txt; do
    [ -f "$work/$f" ] || : >"$work/$f"
done
check "set to halt, the stack stop halts core 1 after the push: $(text halt-stack.txt | sed -n 1p)" \
    'text halt-stack.txt | sed -n 1p | grep -Eq "halted: core 1.s stack overflowed: sp went to [0-9a-f]{8}, [0-9]+ bytes below its lowest address [0-9a-f]{8}, by [0-9a-f]{8} \(descend\)$" &&
     text halt-stack.txt | grep -Eq "^== Core 1: .*\(descend\+0x[0-9a-f]+\)$"'
check "with the calls that led there to see: $(text halt.txt | grep -c "descend+0x") calls of descend(), the last one just entered" \
    'text halt.txt | grep -Eq "^\[picocalc-sim\] #0 +[0-9a-f]{8} +descend\+0x2$" &&
     [ "$(text halt.txt | grep -c "^\[picocalc-sim\] #[0-9]* *[0-9a-f]* *descend+0x")" -ge 20 ]'
check "the null pointer stop halts core 0 at the read, and again at the write: $(text halt-last.txt | sed -n 1p)" \
    'text halt-null.txt | sed -n 1p | grep -q "halted: core 0 read 4 bytes at 00000008 through a null pointer" &&
     text halt-null.txt | grep -Eq "^== Core 0: .*\(null_read\+0x[0-9a-f]+\)$" &&
     text halt-last.txt | sed -n 1p | grep -q "halted: core 0 wrote 4 bytes at 00000004 through a null pointer" &&
     text halt-last.txt | grep -Eq "^== Core 0: .*\(null_write\+0x[0-9a-f]+\)$"'

# Stepping one instruction at a time into the large frame from a breakpoint at its function.
{
    echo "debug on stack-overflow log"
    echo "debug break big"
    echo "debug wait 60000"
    for i in 1 2 3 4 5 6; do
        echo "debug step"
    done
    echo "debug events $work/step-events.txt"
    echo "quit 0"
} >"$work/step.pcs"
run step.pcs
[ -f "$work/step-events.txt" ] || : >"$work/step-events.txt"
halted=$(text step-events.txt | grep -n "reached a breakpoint at [0-9a-f]* (big)$" | cut -d: -f1)
stepped=$(text step-events.txt | grep -n "stack overflowed.* (big+0x[0-9a-f]*)$" | cut -d: -f1)
check "an overflow is reported for an instruction that is stepped: $(text step-events.txt | tail -n 1 | cut -d' ' -f2-)" \
    '[ -n "$halted" ] && [ -n "$stepped" ] && [ "$stepped" -gt "$halted" ]'

# The UF2 with no ELF file beside it, so that no names are loaded with it and the stack's lowest
# address has to be given.
cp "${elf%.elf}.uf2" "$work/alone.uf2"
lowest=$(text log.txt | sed -n 's/.*core 0 below \([0-9a-f]*\) (__StackBottom).*/\1/p' | sed -n 1p)
finished=$(text dump-off.txt | sed -n 's/^== Core 0: .* at \([0-9a-f]*\) (finished)$/\1/p')
{
    echo "debug on stack-overflow"
    echo "debug on stack-overflow 0x$lowest"
    echo "debug on stack-overflow 0x$lowest core 0 log"
    echo "debug on null-pointer log"
    echo "debug stops"
    echo "debug break 0x$finished"
    echo "debug wait 60000"
    echo "debug events $work/alone-events.txt"
    echo "quit 0"
} >"$work/alone.pcs"
run alone.pcs "$work/alone.uf2"
cp "$work/err.log" "$work/alone.txt"
[ -f "$work/alone-events.txt" ] || : >"$work/alone-events.txt"
check "with a UF2 alone the stack stop asks for the stack's lowest address, and for the core with it" \
    'text alone.txt | grep -q "debug on stack-overflow: Where the stack ends is not known without the firmware.s names" &&
     text alone.txt | grep -q "debug on stack-overflow 0x$lowest: Say which core.s stack ends at 0x$lowest: core 0 or core 1\.$"'
check "and given them reports core 0's $((nforms + 6)) overflows by address: $(text alone-events.txt | grep "stack overflowed" | sed -n 2p | cut -d' ' -f2-)" \
    'text alone.txt | grep -q "stack-overflow core 0 below $lowest; logs, 0 hits$" &&
     [ "$(text alone-events.txt | grep -c "core 0.s stack overflowed")" -eq $((nforms + 6)) ] &&
     [ "$(text alone-events.txt | grep -c "core 1.s stack overflowed")" -eq 0 ] &&
     text alone-events.txt | grep "stack overflowed" | sed -n 2p | grep -Eq ", by [0-9a-f]{8}$" &&
     [ "$(text alone-events.txt | grep -c "through a null pointer")" -eq 3 ]'

# A restart puts the stop on the new machine's cores, and the same overflows are reported again.
{
    echo "debug on stack-overflow log"
    echo "debug break finished"
    echo "debug wait 60000"
    echo "restart"
    echo "debug run"
    echo "debug wait 60000"
    echo "debug stops"
    echo "quit 0"
} >"$work/again.pcs"
run again.pcs
check "the stack stop goes on after a restart: $(tr -d '\r' <"$work/err.log" | sed -n 's/.*\(logs, [0-9]* hits\)$/\1/p' | sed -n 1p) over the two runs" \
    'tr -d "\r" <"$work/err.log" | grep -q "1: stack-overflow .*; logs, $((2 * hits)) hits$"'

# What the commands list, take away and refuse.
{
    echo "debug halt"
    echo "debug on stack-overflow core 1 once"
    echo "debug on null-pointer core 0 log"
    echo "debug stops"
    echo "debug off stack-overflow"
    echo "debug stops"
    echo "debug off null-pointer"
    echo "debug stops"
    echo "debug on stack-overflow 0 core 0"
    echo "debug on stack-overflow nowhere core 0"
    echo "debug on sideways"
    echo "quit 0"
} >"$work/say.pcs"
run say.pcs
check "the stops are listed with their options and taken away by kind" \
    'tr -d "\r" <"$work/err.log" | grep -Eq "1: stack-overflow core 1 below [0-9a-f]{8} \(__StackOneBottom\), once; halts, 0 hits$" &&
     [ "$(tr -d "\r" <"$work/err.log" | grep -c "2: null-pointer on core 0; logs, 0 hits$")" -eq 2 ] &&
     [ "$(tr -d "\r" <"$work/err.log" | grep -c "stack-overflow core 1 below")" -eq 1 ] &&
     tr -d "\r" <"$work/err.log" | grep -q "No stops are set\.$"'
check "a stack that ends at address 0, an address that names nothing and an event there is not are refused" \
    'tr -d "\r" <"$work/err.log" | grep -q "A stack cannot end at address 0\.$" &&
     tr -d "\r" <"$work/err.log" | grep -q "debug on stack-overflow nowhere core 0: There is no register or symbol \"nowhere\"\.$" &&
     tr -d "\r" <"$work/err.log" | grep -q "on needs sd-write, sd-read, net-connect, fault, stack-overflow or null-pointer\.$"'

[ -z "$fail" ]

#!/bin/sh
# Runs tests/calls' build under the script's debug commands, and fails unless stepping over the call
# by which down() recurses stops after that call in the same frame, rather than where a deeper call
# returns to the same instruction first, and unless a breakpoint on isr_hardfault, which the ELF file
# gives no size, stops the fault there under that name. Then fails unless the calls that led to
# leaf() are found from the ELF file's call frame information, from the functions' prologues when it
# has none or its entries lead out of the section, and from return addresses on the stack with a UF2
# alone, on core 1 within its own stack, where Step out from partway through a function, after a
# call it made has returned, still stops in its caller; Step out stops in each caller in turn,
# down() included, in down(3) from the start of down(2) though deeper calls return to the same
# instruction first, and in main() from frame_hog() once it has given back its stack, where the
# prologue alone would mislead; the call frame information finds main() past on_the_stack(), whose
# array leaves only its frame pointer to go by; the calls run through an interrupt and through the
# fault to main(); core 1's calls end at the boot ROM code that started it; and, stepping one
# instruction at a time through main()'s calls, the interrupt, core 1's function and the fault,
# each step changes the calls only as a call, a return or an exception would, with none guessed at,
# and with no call frame information only on_the_stack()'s caller guessed at; and Step out from
# by_ip(), which returns through r12, stops in main() after it has popped what it pushed.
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
# A dump's call stack for core 0, or for core 1, a frame on each line as "pc  name  (note)".
calls_of() {
    core0 "$1" | sed -n '/^Calls:/,$s/^  #[0-9]* *//p'
}
core1_calls_of() {
    tr -d '\r' <"$work/$1" | sed -n '/^== Core 1/,/^== [^C]/p' | sed -n '/^Calls:/,$s/^  #[0-9]* *//p'
}
# The calls' addresses, or their names, on one line.
pcs_of() {
    calls_of "$1" | awk '{printf "%s ", $1}'
}
names_of() {
    calls_of "$1" | awk '{printf "%s ", $2}'
}
run() {
    timeout 60 "$picocalc_sim" --headless --flash none --no-card --board "$board" \
        ${PICOCALC_SIM_ROM:+--rom "$PICOCALC_SIM_ROM"} --script "$work/$1" "${2:-$elf}" >"$work/out.log" 2>"$work/err.log"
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

# The instruction after frame_hog's add sp, #160 in each build.
case $board in
pico2) given_back=frame_hog+0x2a ;;
*) given_back=frame_hog+0x22 ;;
esac
cat >"$work/calls.pcs" <<EOF
debug break leaf
debug wait 3000
debug clear leaf
debug dump $work/leaf.txt
debug out 0
debug dump $work/out1.txt
debug out 0
debug dump $work/out2.txt
debug out 0
debug dump $work/out3.txt
debug break $given_back
debug run
debug wait 3000
debug clear $given_back
debug dump $work/hog.txt
debug out 0
debug dump $work/hog-out.txt
debug break leaf if r0 == 22
debug run
debug wait 3000
debug clear leaf
debug dump $work/vla.txt
debug break in_irq
debug run
debug wait 3000
debug clear in_irq
debug dump $work/irq.txt
debug break on_core1
debug run
debug wait 3000
debug clear on_core1
debug dump $work/core1.txt
debug on fault
debug run
debug wait 3000
debug dump $work/fault.txt
quit 0
EOF
run calls.pcs
check "the calls at leaf from the call frame information: $(names_of leaf.txt)" \
    'names_of leaf.txt | grep -Eq "^leaf (down\+0x[0-9a-f]+ ){3,4}main\+0x[0-9a-f]+ $" && ! calls_of leaf.txt | grep -q "(a return"'
for n in 1 2 3; do
    from=$([ $n = 1 ] && echo leaf.txt || echo out$((n - 1)).txt)
    check "step out $n stopped at $(pc_of out$n.txt) with sp $(sp_of out$n.txt), the caller $(pcs_of $from | cut -d" " -f2) found before it" \
        '[ -n "$(pc_of out$n.txt)" ] && [ "$(pc_of out$n.txt)" = "$(pcs_of $from | cut -d" " -f2)" ] &&
         [ $((0x$(sp_of out$n.txt))) -ge $((0x$(sp_of $from))) ]'
done
check "the last two step outs stopped at the same return address in down, with sp going up" \
    '[ "$(pc_of out2.txt)" = "$(pc_of out3.txt)" ] && [ $((0x$(sp_of out3.txt))) -gt $((0x$(sp_of out2.txt))) ]'
check "step out from $given_back, after frame_hog gave back its stack, stopped in $(calls_of hog-out.txt | head -n 1)" \
    'calls_of hog-out.txt | head -n 1 | grep -q "  main+0x[0-9a-f]*$" && ! calls_of hog.txt | grep -q "(a return"'
check "the calls past on_the_stack's array: $(calls_of vla.txt | tr -s " " | tr "\n" ";")" \
    'names_of vla.txt | grep -Eq "^leaf on_the_stack\+0x[0-9a-f]+ main\+0x[0-9a-f]+ $" && ! calls_of vla.txt | grep -q "(a return"'
check "the calls in the interrupt: $(names_of irq.txt)" \
    'names_of irq.txt | grep -Eq "^in_irq .* main\+0x[0-9a-f]+ $" && calls_of irq.txt | grep -q "(where IRQ [0-9]* interrupted it)$"'
check "the calls on core 1, to the boot ROM that started it: $(core1_calls_of core1.txt | tr -s " " | tr "\n" ";")" \
    'core1_calls_of core1.txt | awk "{print \$2}" | tr "\n" " " | grep -Eq "^on_core1 core1_main\+0x[0-9a-f]+ (core1_wrapper\+0x[0-9a-f]+ )? $" &&
     core1_calls_of core1.txt | tail -n 1 | grep -Eq "^0000[0-7][0-9a-f]{3}$"'
check "the calls at the fault: $(names_of fault.txt)" \
    'names_of fault.txt | grep -Eq "^isr_hardfault fault_here main\+0x[0-9a-f]+ $" &&
     calls_of fault.txt | sed -n 2p | grep -q "fault_here  (where HardFault interrupted it)$"'

cat >"$work/recur.pcs" <<EOF
debug break down
debug wait 3000
debug run
debug wait 3000
debug clear down
debug dump $work/down2.txt
debug out 0
debug dump $work/recur.txt
quit 0
EOF
run recur.pcs
check "step out from down(2) at $(pc_of down2.txt) stopped in down(3): $(calls_of recur.txt | tr -s " " | tr "\n" ";")" \
    'names_of down2.txt | grep -Eq "^down down\+0x[0-9a-f]+ main" && names_of recur.txt | grep -Eq "^down\+0x[0-9a-f]+ main\+0x[0-9a-f]+ $"'

# The ELF file with its call frame information hidden under another section name.
python3 -I -c 'import sys; d = open(sys.argv[1], "rb").read(); open(sys.argv[2], "wb").write(d.replace(b".debug_frame\0", b".nodbg_frame\0"))' \
    "$elf" "$work/prologue.elf"
cat >"$work/prologue.pcs" <<EOF
debug break leaf
debug wait 3000
debug dump $work/prologue.txt
quit 0
EOF
run prologue.pcs "$work/prologue.elf"
check "the calls at leaf from prologues alone: $(names_of prologue.txt)" \
    '[ "$(names_of prologue.txt)" = "$(names_of leaf.txt)" ] && ! calls_of prologue.txt | grep -q "(a return"'

# The UF2 with no ELF file beside it, so with no names.
cp "${elf%.elf}.uf2" "$work/alone.uf2"
core1_at=$(core1_calls_of core1.txt | head -n 1 | cut -d" " -f1)
# Where down's recursive call and on_the_stack's call to leaf return to, and on_the_stack's caller.
down_ret=$(calls_of leaf.txt | grep "  down+" | tail -n 1 | cut -d" " -f1)
vla_ret=$(pcs_of vla.txt | cut -d" " -f2)
vla_caller=$(pcs_of vla.txt | cut -d" " -f3)
cat >"$work/scan.pcs" <<EOF
debug break $(pcs_of leaf.txt | cut -d" " -f1)
debug wait 3000
debug dump $work/scan.txt
debug clear $(pcs_of leaf.txt | cut -d" " -f1)
debug break $down_ret
debug run
debug wait 3000
debug clear $down_ret
debug dump $work/scan-down.txt
debug out 0
debug dump $work/scan-down-out.txt
debug break $vla_ret
debug run
debug wait 3000
debug clear $vla_ret
debug dump $work/scan-vla.txt
debug out 0
debug dump $work/scan-vla-out.txt
debug break $core1_at
debug run
debug wait 3000
debug dump $work/scan1.txt
quit 0
EOF
run scan.pcs "$work/alone.uf2"
check "the calls at leaf from the stack alone: $(pcs_of scan.txt)" \
    'case "$(pcs_of scan.txt)" in "$(pcs_of leaf.txt)"*) true ;; *) false ;; esac &&
     [ "$(calls_of scan.txt | grep -c "(a return address found on the stack)$")" -ge 3 ]'
check "step out from $down_ret with the stack alone, after down's recursive call returned there, stopped at $(pc_of scan-down-out.txt) with sp $(sp_of scan-down-out.txt), up from $(sp_of scan-down.txt)" \
    '[ -n "$down_ret" ] && [ "$(pc_of scan-down.txt)" = "$down_ret" ] && [ "$(pc_of scan-down-out.txt)" = "$down_ret" ] &&
     [ $((0x$(sp_of scan-down-out.txt))) -gt $((0x$(sp_of scan-down.txt))) ]'
check "step out from $vla_ret with the stack alone, after on_the_stack's call to leaf returned there, stopped at $(pc_of scan-vla-out.txt), where main called it" \
    '[ -n "$vla_ret" ] && [ "$(pc_of scan-vla.txt)" = "$vla_ret" ] && [ "$(pc_of scan-vla-out.txt)" = "$vla_caller" ]'
check "the calls on core 1 from its stack alone, to the boot ROM: $(core1_calls_of scan1.txt | awk '{printf "%s ", $1}')" \
    '[ "$(core1_calls_of scan1.txt | head -n 1 | cut -d" " -f1)" = "$core1_at" ] &&
     core1_calls_of scan1.txt | tail -n 1 | grep -Eq "^0000[0-7][0-9a-f]{3} "'

# Every frame entry's CIE pointer just under 4 GB, as a damaged file might have it.
python3 -I -c 'import struct, sys
b = bytearray(open(sys.argv[1], "rb").read())
shoff, = struct.unpack_from("<I", b, 32)
shentsize, shnum, shstrndx = struct.unpack_from("<HHH", b, 46)
names, = struct.unpack_from("<I", b, shoff + shstrndx * shentsize + 16)
for i in range(shnum):
    name, = struct.unpack_from("<I", b, shoff + i * shentsize)
    if b[names + name:names + name + 13] == b".debug_frame\0":
        off, size = struct.unpack_from("<II", b, shoff + i * shentsize + 16)
at = 0
while at + 16 <= size:
    length, cie = struct.unpack_from("<II", b, off + at)
    if cie != 0xffffffff:
        struct.pack_into("<I", b, off + at + 4, 0xfffffffe)
    at += length + 4
open(sys.argv[2], "wb").write(b)' "$elf" "$work/damaged.elf"
sed "s/prologue.txt/damaged.txt/" "$work/prologue.pcs" >"$work/damaged.pcs"
run damaged.pcs "$work/damaged.elf"
check "the calls at leaf with frame entries that lead out of .debug_frame: $(names_of damaged.txt)" \
    '[ "$(names_of damaged.txt)" = "$(names_of leaf.txt)" ]'

# One instruction at a time from main(), through its calls from down() on, the interrupt, core 1's
# function and the fault, with the calls logged after each step.
steps() {
    yes "$(printf 'debug step %s\ndebug bt %s' "$1" "$1")" | head -n $((2 * $2))
}
stretch() {
    printf 'debug print SEGMENT\ndebug break %s\ndebug run\ndebug wait 3000\ndebug clear %s\ndebug bt %s\n' "$1" "$1" "$2"
    steps "$2" "$3"
}
{
    printf 'debug break main\ndebug wait 3000\ndebug clear main\ndebug bt 0\n'
    steps 0 1500
    stretch down 0 3000
    stretch alarm_fired 0 2500
    stretch core1_main 1 200
    stretch fault_here 0 60
    echo "quit 0"
} >"$work/steps.pcs"
run steps.pcs
tr -d '\r' <"$work/err.log" >"$work/steps.log"
python3 "$(dirname "$0")/calls-steps.py" "$work/steps.log" >"$work/steps.txt" 2>&1
stepped=$?
# The functions whose instructions the steps must have gone through for the check to mean anything.
missed=
for f in down frame_hog on_the_stack high_registers by_ip strcmp _veneer alarm_pool_irq_handler core1_main isr_hardfault; do
    grep -q "#0  [0-9a-f]\{8\}  [A-Za-z0-9_]*$f" "$work/steps.log" || missed="$missed $f"
done
cp "$work/steps.txt" "$work/err.log"
check "the calls after each step: $(tail -n 1 "$work/steps.txt")${missed:+, never in$missed}" \
    '[ $stepped -eq 0 ] && [ -z "$missed" ] && grep -q "^7260 steps, .* 1 exceptions$" "$work/steps.txt"'

# The same steps with no call frame information, where only on_the_stack()'s caller has to be
# guessed at.
run steps.pcs "$work/prologue.elf"
tr -d '\r' <"$work/err.log" >"$work/steps.log"
python3 "$(dirname "$0")/calls-steps.py" "$work/steps.log" on_the_stack >"$work/err.log" 2>&1
stepped=$?
check "the calls after each step from the functions' instructions alone: $(tail -n 1 "$work/err.log")" '[ $stepped -eq 0 ]'

# by_ip() has popped what it pushed by its ADD, which only its remaining instructions show.
cat >"$work/ip.pcs" <<EOF
debug break by_ip+0xa
debug wait 3000
debug dump $work/ip.txt
debug out 0
debug dump $work/ip-out.txt
quit 0
EOF
run ip.pcs
check "step out from by_ip+0xa, which returns through r12, stopped at $(pc_of ip-out.txt), where main called it: $(names_of ip.txt)" \
    '[ -n "$(pc_of ip-out.txt)" ] && [ "$(pc_of ip-out.txt)" = "$(pcs_of ip.txt | cut -d" " -f2)" ] &&
     names_of ip.txt | grep -Eq "^by_ip\+0xa main\+0x[0-9a-f]+ $"'

[ -z "$fail" ]

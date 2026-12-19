#!/bin/sh
# Runs tests/history's build with execution history on, and fails unless: the machine ends up
# exactly as it does with history off; the instructions listed for a stretch of code are those the
# core is at when it is stepped through the stretch, and the same again when it runs through it;
# thousands of steps in a row are all listed; a whole run gives the same history from translated
# code, from the block interpreter and from single instructions, and the same instructions in the
# same order with repeats not counted; each loop is listed once with the number of turns it had, the
# loop inside another one too; each instruction ran as often as the firmware makes it; the SVC, the
# three SysTick interrupts and the HardFault are noted where they were taken and returned from, and
# core 1's reset where it happened; a core can be listed alone, and to a file; a listing that starts
# inside a loop says so; what ran while history was off is left out and marked; the history goes on
# through a restart, which is marked; a UF2 alone is listed without names; and the commands refuse
# what they cannot do.
#   ci/history-test.sh PICOCALC_SIM pico2|pico ELF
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
# One core's part of a written history, without its heading.
core() {
    text "$1" | awk -v want="core $2" '/^core [01]/ { on = index($0, want) == 1; next } on'
}
# How many of a core's instructions in a file written by history full are in a function at an offset.
ran() {
    core "$1" "$2" | grep -c "($3)\$"
}

# The whole machine as a dump shows it once core 0 reaches finished(), with history on from the
# start and with it off.
for way in on off; do
    {
        [ $way = off ] || echo "debug history on"
        echo "debug break finished"
        echo "debug wait 60000"
        echo "debug dump $work/dump-$way.txt"
        echo "quit 0"
    } >"$work/dump.pcs"
    run dump.pcs
    [ -f "$work/dump-$way.txt" ] || : >"$work/dump-$way.txt"
done
check "the machine reached finished(): $(text dump-off.txt | sed -n 's/^== Core 0: //p')" \
    'text dump-off.txt | grep -q "^== Core 0: .*(finished)$"'
check "recording what the cores ran left the machine as it is without it" 'cmp -s "$work/dump-on.txt" "$work/dump-off.txt"'

# The first instructions of the stretch, one step at a time, with where the core is before each.
steps=120
{
    echo "debug break stretch_start"
    echo "debug wait 60000"
    echo "debug history on"
    i=0
    while [ $i -lt $steps ]; do
        echo "debug print at {pc:x}"
        echo "debug step"
        i=$((i + 1))
    done
    echo "debug history full $work/step.txt"
    echo "quit 0"
} >"$work/step.pcs"
run step.pcs
[ -f "$work/step.txt" ] || : >"$work/step.txt"
text err.log | sed -n 's/^.* at 0x\([0-9a-f]*\)$/\1/p' >"$work/stepped.txt"
core step.txt 0 | cut -c1-8 | sed 's/^0*//' >"$work/step-addrs.txt"
check "stepping lists each instruction the core was at, in order" \
    '[ "$(wc -l <"$work/stepped.txt")" -eq $steps ] && cmp -s "$work/stepped.txt" "$work/step-addrs.txt"'
check "and nothing for the core that was not stepped" '! text step.txt | grep -q "^core 1"'

# The same stretch at full speed.
{
    echo "debug break stretch_start"
    echo "debug wait 60000"
    echo "debug history on"
    echo "debug break stretch_end"
    echo "debug run"
    echo "debug wait 60000"
    echo "debug history full $work/run.txt"
    echo "debug history write $work/run-folded.txt"
    echo "quit 0"
} >"$work/run.pcs"
run run.pcs
[ -f "$work/run.txt" ] || : >"$work/run.txt"
[ -f "$work/run-folded.txt" ] || : >"$work/run-folded.txt"
check "running through the stretch lists the same instructions" \
    'core run.txt 0 | head -n $steps >"$work/run-head.txt" && core step.txt 0 | cmp -s - "$work/run-head.txt"'
check "up to the call the core is halted after" \
    'core run.txt 0 | tail -n 1 | grep -Eq "^[0-9a-f]{8}  bl 0x[0-9a-f]+ +\(main\+0x[0-9a-f]+\)$" &&
     [ "$(ran run.txt 0 "loop_plain+0x4")" -eq 12 ] && [ "$(ran run.txt 0 "loop_nested+0x6")" -eq 12 ] &&
     [ "$(ran run.txt 0 leaf)" -eq 5 ]'

# More steps in a row than the records a core holds between two looks at them, and a run from the
# same place.
many=5000
for way in step run; do
    {
        echo "debug break stretch_end"
        echo "debug wait 60000"
        echo "debug history on"
        if [ $way = step ]; then
            i=0
            while [ $i -lt $many ]; do
                echo "debug step"
                i=$((i + 1))
            done
        else
            echo "debug break loops_done"
            echo "debug run"
            echo "debug wait 60000"
        fi
        echo "debug history full $work/many-$way.txt"
        echo "quit 0"
    } >"$work/many.pcs"
    run many.pcs
    [ -f "$work/many-$way.txt" ] || : >"$work/many-$way.txt"
done
check "$many steps in a row list the $many instructions that a run from the same place starts with" \
    'core many-step.txt 0 >"$work/many-step-0.txt" && [ "$(wc -l <"$work/many-step-0.txt")" -eq $many ] &&
     core many-run.txt 0 | head -n $many | cmp -s - "$work/many-step-0.txt"'

# Listings asked for part-way through the stretch, which leave what is recorded as it is without
# them.
{
    echo "debug break stretch_start"
    echo "debug wait 60000"
    echo "debug history on"
    i=0
    while [ $i -lt 84 ]; do
        echo "debug step"
        i=$((i + 1))
        [ $((i % 7)) -ne 0 ] || echo "debug history 3"
    done
    echo "debug break stretch_end"
    echo "debug run"
    echo "debug wait 60000"
    echo "debug history write $work/peek.txt"
    echo "quit 0"
} >"$work/peek.pcs"
run peek.pcs
check "listing the history part-way through leaves it as it is without the listings" \
    '[ "$(text err.log | grep -c "instructions are kept:$")" -ge 12 ] && [ -s "$work/run-folded.txt" ] &&
     cmp -s "$work/peek.txt" "$work/run-folded.txt"'

# Code that was translated before history went on, with no breakpoint set or cleared after that
# to have it translated again.
{
    echo "debug break loops_done"
    echo "debug break again_done"
    echo "debug wait 60000"
    echo "debug history on"
    echo "debug run"
    echo "debug wait 60000"
    echo "debug history full $work/again.txt"
    echo "quit 0"
} >"$work/again.pcs"
run again.pcs
[ -f "$work/again.txt" ] || : >"$work/again.txt"
check "code that had already run before history went on is recorded when it runs again" \
    '[ "$(ran again.txt 0 "loop_plain+0x4")" -eq 7 ] && core again.txt 0 | tail -n 1 | grep -Eq "^[0-9a-f]{8}  bl 0x[0-9a-f]+ +\(main\+0x[0-9a-f]+\)$"'

# The other way: code translated while history was on runs again after it went off.
{
    echo "debug break stretch_end"
    echo "debug break loops_done"
    echo "debug break again_done"
    echo "debug wait 60000"
    echo "debug history on"
    echo "debug run"
    echo "debug wait 60000"
    echo "debug history off"
    echo "debug run"
    echo "debug wait 60000"
    echo "debug print at {pc}"
    echo "debug history full $work/off.txt"
    echo "quit 0"
} >"$work/off.pcs"
run off.pcs
off=$?
[ -f "$work/off.txt" ] || : >"$work/off.txt"
check "code that ran while history was on runs again after it went off, and is not recorded then" \
    '[ $off -eq 0 ] && [ "$(ran off.txt 0 "loop_plain+0x4")" -eq 1000 ] && ! core off.txt 0 | grep -q "(again_done)"'

# Halted by a stop at the fault, before the handler's first instruction.
{
    echo "debug on fault"
    echo "debug history on"
    echo "debug wait 60000"
    echo "debug history 4 core 0"
    echo "debug history off"
    echo "debug history on"
    echo "debug history 3 core 0"
    echo "quit 0"
} >"$work/stop.pcs"
run stop.pcs
text err.log | sed "s/^\[picocalc-sim\] //" >"$work/stop.txt"
check "halted where a fault is taken, the listing ends with the instruction that faulted and the note of the fault" \
    'sed "/^Recording stopped/q" "$work/stop.txt" | tail -n 2 | head -n 1 | grep -q "^     -- HardFault taken (exception 3) --$" &&
     sed "/^Recording stopped/q" "$work/stop.txt" | tail -n 3 | head -n 1 | grep -Eq "^     [0-9a-f]{8}  udf #1 +\(fault_here\)$"'
check "and the note is kept when history goes off and on there" \
    'tail -n 1 "$work/stop.txt" | grep -q "^     -- history was off --$" &&
     tail -n 2 "$work/stop.txt" | head -n 1 | grep -q "^     -- HardFault taken (exception 3) --$"'

# A listing that starts two instructions before the end of the loop that calls leaf.
after=$(core run-folded.txt 0 | awk '/^\^    ran 4 times$/ { n = 0; next } /^     [0-9a-f]/ { n++ } END { print n + 0 }')
{
    sed -n '1,/^debug wait/p;/^debug history on/,/^debug wait/p' "$work/run.pcs"
    echo "debug history $((after + 2)) core 0"
    echo "quit 0"
} >"$work/part.pcs"
run part.pcs
text err.log | sed "s/^\[picocalc-sim\] //" >"$work/part.txt"
check "a listing that starts inside a loop has as many instructions as asked for, and says the loop started before them" \
    '[ "$(grep -Ec "^[| ]    [0-9a-f]{8}  " "$work/part.txt")" -eq $((after + 2)) ] &&
     [ "$(grep -Ec "^\|    [0-9a-f]{8}  " "$work/part.txt")" -eq 2 ] &&
     sed -n "/^|    /{n;n;p;q}" "$work/part.txt" | grep -q "^\^    ran 4 times, from before the first one listed$"'

# The whole run, four ways.
{
    echo "debug break stretch_start"
    echo "debug wait 60000"
    echo "debug history on"
    echo "debug clear stretch_start"
    echo "debug break finished"
    echo "debug run"
    echo "debug wait 60000"
    echo "debug history write $work/all.txt"
    echo "debug history full $work/all-full.txt"
    echo "debug history 12"
    echo "debug history 5 core 1"
    echo "debug history 3000 core 0 write $work/last.txt"
    echo "debug history 40 core 1 full $work/last-full.txt"
    echo "quit 0"
} >"$work/all.pcs"
for way in jit blocks steps plain; do
    case $way in
    jit) run all.pcs ;;
    blocks) PICOCALC_SIM_NO_JIT=1 run all.pcs ;;
    steps) PICOCALC_SIM_NO_BLOCKS=1 run all.pcs ;;
    plain) PICOCALC_SIM_HISTORY_PLAIN=1 run all.pcs ;;
    esac
    for f in all.txt all-full.txt; do
        [ -f "$work/$f" ] && mv "$work/$f" "$work/$way-$f" || : >"$work/$way-$f"
    done
    cp "$work/err.log" "$work/$way.log"
done
cp "$work/jit.log" "$work/err.log"
check "translated code, the block interpreter and single instructions give the same history" \
    '[ -s "$work/jit-all.txt" ] && cmp -s "$work/jit-all.txt" "$work/blocks-all.txt" &&
     cmp -s "$work/jit-all.txt" "$work/steps-all.txt"'
check "and the same instructions in the same order, as they are with repeats not counted" \
    '[ -s "$work/jit-all-full.txt" ] && cmp -s "$work/jit-all-full.txt" "$work/blocks-all-full.txt" &&
     cmp -s "$work/jit-all-full.txt" "$work/steps-all-full.txt" && cmp -s "$work/jit-all-full.txt" "$work/plain-all-full.txt" &&
     ! text plain-all.txt | grep -q "ran [0-9]* times" && ! cmp -s "$work/jit-all.txt" "$work/plain-all.txt"'
bar='^\|    [0-9a-f]{8}  '
check "a loop of 1000 turns is listed once, as run 998 times between its first turn and its last" \
    'core jit-all.txt 0 | grep -B3 "^\^    ran 998 times$" >"$work/loop.txt" &&
     sed -n 1p "$work/loop.txt" | grep -Eq "${bar}adds r1, r1, r0 +\(loop_plain\+0x2\)$" &&
     sed -n 2p "$work/loop.txt" | grep -Eq "${bar}subs r0, #1 +\(loop_plain\+0x4\)$" &&
     sed -n 3p "$work/loop.txt" | grep -Eq "${bar}bne.n 0x[0-9a-f]+ +\(loop_plain\+0x6\)$"'
check "a loop inside another has its own count beside the outer one's bar" \
    'core jit-all.txt 0 | grep -B3 "^|^   ran 38 times$" | head -n 3 | grep -c "^||   [0-9a-f]\{8\}  .*(loop_nested+0x[468])$" | grep -qx 3 &&
     core jit-all.txt 0 | grep -A12 "^|^   ran 38 times$" | grep -q "^\^    ran 5 times$"'
check "a loop that calls a function each turn is counted with the function in it" \
    'core jit-all.txt 0 | grep -B9 "^\^    ran 299 times$" | grep -Eq "${bar}adds r0, #3 +\(leaf\)$"'
check "each instruction is there as many times as it ran" \
    '[ "$(ran jit-all-full.txt 0 "loop_plain+0x4")" -eq 1019 ] && [ "$(ran jit-all-full.txt 0 "loop_nested+0x6")" -eq 252 ] &&
     [ "$(ran jit-all-full.txt 0 leaf)" -eq 305 ] && [ "$(ran jit-all-full.txt 1 "loop_plain+0x4")" -eq 50 ]'
check "two loops of six turns with the same code after each are told apart, and the turn after them is not counted with either" \
    '[ "$(ran jit-all-full.txt 0 twin_j)" -eq 6 ] && [ "$(ran jit-all-full.txt 0 twin_i)" -eq 7 ] &&
     [ "$(ran jit-all-full.txt 0 twin_t)" -eq 2 ] &&
     [ "$(core jit-all.txt 0 | grep -E -A3 "${bar}ldmia r3!, \{r2\} +\(twin_[ji]\)$" | grep -c "^\^    ran 6 times$")" -eq 2 ]'
check "the SVC is noted between the instruction that made it and its handler, and its return before the next one" \
    'core jit-all-full.txt 0 | grep -A1 "svc 0 .*(svc_once)$" | tail -n 1 | grep -q "^-- SVCall taken (exception 11) --$" &&
     core jit-all-full.txt 0 | grep -A1 "^-- SVCall taken" | tail -n 1 | grep -q "(isr_svcall)$" &&
     core jit-all-full.txt 0 | grep -A1 "^-- returned from SVCall (exception 11) --$" | tail -n 1 | grep -q "(svc_once+0x2)$"'
check "each of the three SysTick interrupts is noted with its handler after it, and its return" \
    '[ "$(core jit-all-full.txt 0 | grep -A1 "^-- SysTick taken (exception 15) --$" | grep -c "(isr_systick)$")" -eq 3 ] &&
     [ "$(core jit-all-full.txt 0 | grep -c "^-- returned from SysTick (exception 15) --$")" -eq 3 ]'
check "the HardFault is noted after the instruction that faulted, and the history ends in its handler" \
    'core jit-all-full.txt 0 | grep -A2 "udf.*(fault_here)$" >"$work/fault.txt" &&
     sed -n 2p "$work/fault.txt" | grep -q "^-- HardFault taken (exception 3) --$" &&
     sed -n 3p "$work/fault.txt" | grep -q "(isr_hardfault)$" &&
     core jit-all-full.txt 0 | tail -n 1 | grep -q "(isr_hardfault+0x[0-9a-f]*)$"'
check "core 1's loop is counted too, and its reset is noted with the boot ROM's code after it" \
    'core jit-all.txt 1 | grep -q "^\^    ran 48 times$" &&
     core jit-all.txt 1 | grep -A1 "^     -- core 1 was reset --$" | tail -n 1 | grep -Eq "^     0000[0-9a-f]{4}  "'
check "history 12 lists the last 12 instructions of each core, and history 5 core 1 those of core 1 alone" \
    'text jit.log | sed "s/^\[picocalc-sim\] //" >"$work/said.txt" &&
     [ "$(grep -c "^core 0, the newest last; [0-9]* instructions are kept:$" "$work/said.txt")" -eq 1 ] &&
     [ "$(grep -c "^core 1, the newest last; [0-9]* instructions are kept:$" "$work/said.txt")" -eq 2 ] &&
     [ "$(awk "/^core 0/ { on = 1; next } /^core 1/ { on = 0 } on" "$work/said.txt" | grep -Ec "^     [0-9a-f]{8}  ")" -eq 12 ] &&
     [ "$(awk "/^core 1/ { n++; next } n == 2" "$work/said.txt" | grep -Ec "^     [0-9a-f]{8}  ")" -eq 5 ] &&
     grep -q "^     -- HardFault taken (exception 3) --$" "$work/said.txt"'
check "a number and a core go with a file too: the last 3000 instructions of core 0 as listed, and the last 40 of core 1 one to a line" \
    '[ "$(text last.txt | grep -c "^core")" -eq 1 ] && text last.txt | head -n 1 | grep -q "^core 0, the newest last; " &&
     [ "$(text last.txt | grep -Ec "^[| ]{4} [0-9a-f]{8}  ")" -eq 3000 ] &&
     text last.txt | tail -n 4 >"$work/last-tail.txt" && core jit-all.txt 0 | tail -n 4 | cmp -s - "$work/last-tail.txt" &&
     text last-full.txt | head -n 1 | grep -q "^core 1, the last 40 of [0-9]* instructions kept:$" &&
     [ "$(text last-full.txt | grep -Ec "^[0-9a-f]{8}  ")" -eq 40 ] &&
     text last-full.txt | tail -n 5 >"$work/last-full-tail.txt" && core jit-all-full.txt 1 | tail -n 5 | cmp -s - "$work/last-full-tail.txt"'

# Off and on again, a restart, and what the commands say.
{
    echo "debug break loops_done"
    echo "debug wait 60000"
    echo "debug history 5"
    echo "debug history write $work/none.txt"
    echo "debug history off"
    echo "debug history sideways"
    echo "debug history 0"
    echo "debug history 5 7"
    echo "debug history on"
    echo "debug history on"
    echo "debug history 5"
    echo "debug break exceptions_done"
    echo "debug run"
    echo "debug wait 60000"
    echo "debug history off"
    echo "debug break core1_reset_done"
    echo "debug run"
    echo "debug wait 60000"
    echo "debug history on"
    echo "debug break finished"
    echo "debug run"
    echo "debug wait 60000"
    echo "debug history write $work/gap.txt"
    echo "debug history write $work/no/such/folder/gap.txt"
    echo "restart"
    echo "debug run"
    echo "debug wait 60000"
    echo "debug history write $work/restart.txt"
    echo "debug history clear"
    echo "debug history 5"
    echo "debug history off"
    echo "debug history 5"
    echo "quit 0"
} >"$work/say.pcs"
run say.pcs
for f in gap.txt restart.txt; do
    [ -f "$work/$f" ] || : >"$work/$f"
done
check "with nothing recorded the listing and the file are refused, and so is what history does not take" \
    '[ "$(text err.log | grep -c "Nothing is recorded: history on starts recording\.$")" -eq 3 ] && [ ! -e "$work/none.txt" ] &&
     text err.log | grep -q "Nothing was being recorded\.$" &&
     [ "$(text err.log | grep -c "history takes on, off, clear, a number of instructions, core 0 or core 1, and write or full with a file, not \"\(sideways\|0\|7\)\"\.$")" -eq 3 ] &&
     text err.log | grep -q "Cannot write .*such/folder/gap.txt\.$"'
check "turning it on and off says so" \
    '[ "$(text err.log | grep -c "Recording what each core runs\.$")" -eq 2 ] &&
     text err.log | grep -q "What each core runs is already being recorded\.$" &&
     text err.log | grep -q "Nothing has been recorded yet\.$" &&
     [ "$(text err.log | grep -c "Recording stopped; what was recorded is kept\.$")" -eq 2 ] &&
     text err.log | grep -q "The history was cleared\.$"'
check "what ran while it was off is left out, with a note where" \
    '[ "$(core gap.txt 0 | grep -c "^     -- history was off --$")" -eq 1 ] &&
     core gap.txt 0 | grep -B1 "^     -- history was off --$" | head -n 1 | grep -q "(main+0x[0-9a-f]*)$" &&
     core gap.txt 0 | grep -q "SysTick taken" && core gap.txt 0 | grep -q "HardFault taken" &&
     core gap.txt 0 | grep -A1 "^     -- history was off --$" | tail -n 1 | grep -q "(core1_reset_done)$" &&
     ! core gap.txt 0 | grep -q "(multicore_" && ! core gap.txt 1 | grep -q "loop_plain"'
check "a restart is noted, with the boot ROM's code after it, and the history goes on to the next halt" \
    '[ "$(core restart.txt 0 | grep -c "^     -- the machine was restarted --$")" -eq 1 ] &&
     core restart.txt 0 | grep -A1 "^     -- the machine was restarted --$" | tail -n 1 | grep -Eq "^[| ]{5}0000[0-9a-f]{4}  " &&
     core restart.txt 0 | grep -B400 "the machine was restarted" | grep -q "HardFault taken" &&
     core restart.txt 0 | tail -n 1 | grep -Eq "bl 0x[0-9a-f]+ +\(main\+0x[0-9a-f]+\)$"'

# A UF2 with no ELF file beside it.
cp "$(dirname "$elf")/$(basename "$elf" .elf).uf2" "$work/alone.uf2"
{
    echo "debug history on"
    echo "wait 3000"
    echo "debug halt"
    echo "debug history 400 core 0"
    echo "quit 0"
} >"$work/uf2.pcs"
run uf2.pcs "$work/alone.uf2"
check "a UF2 alone is listed without names" \
    'text err.log | grep -q "^\[picocalc-sim\]      -- HardFault taken (exception 3) --$" &&
     text err.log | grep -Eq "^\[picocalc-sim\]      [0-9a-f]{8}  udf" && ! text err.log | grep -q "(main\|(fault_here"'

[ -z "$fail" ]

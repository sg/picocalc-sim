#!/bin/sh
# Sets the debugger's stops from a script on tests/gdb's build, and fails unless: a write watch on
# counter halts core 0 after count() stores it, naming the old and new values; the same watch set to
# log lets the firmware run and logs each write; a read watch on release halts where main() reads
# it; a watch for a value halts on the write that stores it; and a fault stop halts with the
# HardFault that a branch to unmapped memory raises. Breakpoints on count() then halt only when
# their condition holds, log a message with values in it and run on, let a number of hits go by and
# go once they have halted, keep to one core, and wait while disabled; expressions follow C's rules
# on unsigned values, a variable's name reads its value and &name gives its address, print shows
# values in each format, mistakes in a condition, message or format are named, and every kind of
# stop is set again as it was when the names are loaded again. Given an ftpserver UF2 for a W board
# as well, it fails unless SD card reads and writes are logged and an active-mode FTP transfer, for
# which the firmware connects to the host, halts the machine at the connect.
#   ci/stops-test.sh PICOCALC_SIM MKCARD pico2|pico ELF [FTPSERVER.uf2]
# PICOCALC_SIM_ROM, if set, is the RP2040 boot ROM for the Pico build.
set -u
picocalc_sim=$1
mkcard=$2
board=$3
elf=$4
ftpserver=${5:-}
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
fail=

check() {
    if ! eval "$2"; then
        echo "FAIL $board: $1"
        fail=1
    fi
}
first() {
    sed -n 1p "$work/$1"
}
# Succeeds if each write of counter in the file adds one to it, and each carries on from the last.
counts_up() {
    sed -n 's/.*(counter): \([0-9a-f]*\) -> \([0-9a-f]*\),.*/\1 \2/p' "$work/$1" | {
        last=
        while read -r old new; do
            [ $((0x$new)) -eq $((0x$old + 1)) ] || exit 1
            [ -z "$last" ] || [ $((0x$old)) -eq "$last" ] || exit 1
            last=$((0x$new))
        done
    }
}

cat >"$work/run.pcs" <<EOF
wait 1500
debug watch counter
debug wait 3000
debug dump $work/write.txt
debug unwatch counter
debug watch counter 4 write log
debug run
wait 300
debug halt
debug events $work/log.txt
debug unwatch all
debug watch release read
debug run
debug wait 3000
debug dump $work/read.txt
debug unwatch all
debug set counter 0
debug watch counter =20
debug run
debug wait 3000
debug dump $work/value.txt
debug stops
debug unwatch all
debug on fault
debug set pc 0xf0000000
debug run
debug wait 3000
debug dump $work/fault.txt
debug off all
debug stops
debug detach
wait 300
quit 0
EOF

timeout 120 "$picocalc_sim" --headless --console --flash none --no-card --board "$board" --timeout 60 \
    ${PICOCALC_SIM_ROM:+--rom "$PICOCALC_SIM_ROM"} --script "$work/run.pcs" "$elf" >"$work/out.log" 2>"$work/err.log"
rc=$?
# The Windows build writes files with CRLF line ends.
for f in write.txt log.txt read.txt value.txt fault.txt err.log; do
    [ -f "$work/$f" ] && tr -d '\r' <"$work/$f" >"$work/$f.lf" && mv "$work/$f.lf" "$work/$f"
done
if [ $rc -ne 0 ]; then
    echo "FAIL $board: the run ended with $rc"
    sed 's/^/    /' "$work/out.log" "$work/err.log"
    exit 1
fi

hex='[0-9a-f]*'
check "the write watch on counter did not halt after count() stored it: $(first write.txt)" \
    'first write.txt | grep -q "halted: core 0 wrote 4 bytes at $hex (counter): $hex -> $hex, by $hex (count+0x$hex)$" &&
    counts_up write.txt'
check "the logging watch did not log counter's writes in order while the firmware ran" \
    '[ "$(grep -c "core 0 wrote 4 bytes at $hex (counter)" "$work/log.txt")" -ge 200 ] && counts_up log.txt'
check "the read watch on release did not halt in main(): $(first read.txt)" \
    'first read.txt | grep -q "halted: core 0 read 4 bytes at $hex (release): 00000000, by $hex (main+0x$hex)$"'
check "the watch for counter = 20 did not halt on the write of 20: $(first value.txt)" \
    'first value.txt | grep -q "(counter): 00000013 -> 00000014, by "'
check "the stop list did not show the value watch with its hit" \
    'grep -q "watch counter ($hex), 4 bytes, write, value = 0x14; halts, 1 hit$" "$work/err.log"'
if [ "$board" = pico ]; then
    fault="core 0 HardFault: bus fault at f0000000"
else
    fault="core 0 HardFault, escalated from BusFault: bus fault at f0000000"
fi
check "the fault stop did not halt with the HardFault: $(first fault.txt)" 'first fault.txt | grep -qF "halted: $fault"'
check "the stop list was not empty after off all" 'grep -q "No stops are set\.$" "$work/err.log"'

cat >"$work/brk.pcs" <<EOF
wait 1500
debug set counter 0
debug break count if counter == 30
debug wait 5000
debug dump $work/cond.txt &counter 4
debug clear count
debug break count log counter {counter}, lr {lr:x}, core {core}
debug run
wait 300
debug halt
debug clear count
debug events $work/brk-log.txt
debug set counter 0
debug break count after 5 once
debug run
debug wait 3000
debug dump $work/after.txt &counter 4
debug stops
debug break count core 1
debug run
wait 300
debug dump $work/core1.txt
debug halt
debug clear count
debug break count disabled
debug stops
debug run
wait 300
debug dump $work/disabled.txt
debug enable all
debug wait 3000
debug dump $work/enabled.txt
debug clear all
debug set r0 (3 + 4) * 2
debug set r1 = 7 - 10
debug set r2 0xd0000000 > 0x20000000
debug set r3 0 && *0xf0000000 == 1
debug set r4 &counter + 4 / 2 << 1
debug set r5 counter == word(&counter)
debug set r6 -1 >> 28
debug set r7 10 % 3 + !0 + ~0
debug set counter = 1234
debug set r8 counter
debug write &counter 0x55
debug write 20030000 0x00434241
debug print values {counter:x} {0xffffffff:d} {0x41:c} {0x7:c}
debug print more "{0x20030000:s}" {0x3fc00000:f} {{braces}} {counter}
debug print {1:q}
debug break count if counter = 5
debug break count if 1f > 1
debug break count log {nosuch}
debug dump $work/expr.txt &counter 4
debug detach
quit 0
EOF
timeout 120 "$picocalc_sim" --headless --console --flash none --no-card --board "$board" --timeout 60 \
    ${PICOCALC_SIM_ROM:+--rom "$PICOCALC_SIM_ROM"} --script "$work/brk.pcs" "$elf" >"$work/brk-out.log" 2>"$work/brk.log"
rc=$?
for f in cond.txt brk-log.txt after.txt core1.txt disabled.txt enabled.txt expr.txt brk.log; do
    [ -f "$work/$f" ] && tr -d '\r' <"$work/$f" >"$work/$f.lf" && mv "$work/$f.lf" "$work/$f"
done
if [ $rc -ne 0 ]; then
    echo "FAIL $board: the breakpoint run ended with $rc"
    sed 's/^/    /' "$work/brk-out.log" "$work/brk.log"
    exit 1
fi
# counter's address, the memory a dump shows, and a register's value as core 0 has it.
counter=$(sed -n '/^== Memory$/{n;s/ .*//p;}' "$work/cond.txt")
memory() {
    sed -n '/^== Memory$/{n;p;}' "$work/$1"
}
reg() {
    sed -n "s/.*\b$2  *\([0-9a-f]\{8\}\).*/\1/p" "$work/$1" | sed -n 1p
}
# Succeeds if the counter values the logging breakpoint gave each add one to the last.
logged_up() {
    sed -n 's/.*(count): counter \([0-9]*\),.*/\1/p' "$work/brk-log.txt" | {
        read -r last || exit 1
        while read -r n; do
            [ "$n" -eq $((last + 1)) ] || exit 1
            last=$n
        done
    }
}
check "the breakpoint on count() if counter == 30 did not halt with counter at 30" \
    'first cond.txt | grep -q "by core 0 at a breakpoint" && [ "$(memory cond.txt)" = "$counter  1e 00 00 00" ]'
check "the logging breakpoint did not log counter, lr and core on each call, counting up" \
    '[ "$(grep -c "core 0 at $hex (count): counter [0-9]*, lr 0x$hex, core 0$" "$work/brk-log.txt")" -ge 200 ] &&
    logged_up'
check "the breakpoint after 5 hits did not halt at the sixth, with counter at 5" \
    'first after.txt | grep -q "by core 0 at a breakpoint" && [ "$(memory after.txt)" = "$counter  05 00 00 00" ]'
check "the breakpoint set to halt once was still listed after it had" 'grep -q "No stops are set\.$" "$work/brk.log"'
check "a breakpoint on count() for core 1 halted core 0" 'first core1.txt | grep -q ", running$"'
check "the disabled breakpoint was not listed as disabled" \
    'grep -q ": break count ($hex), disabled; halts, 0 hits$" "$work/brk.log"'
check "the disabled breakpoint halted the machine" 'first disabled.txt | grep -q ", running$"'
check "enabling the breakpoint did not halt at count()" 'first enabled.txt | grep -q "by core 0 at a breakpoint"'
check "expressions did not give C's answers on unsigned values" \
    '[ "$(reg expr.txt r0) $(reg expr.txt r1) $(reg expr.txt r2) $(reg expr.txt r3)" = "0000000e fffffffd 00000001 00000000" ] &&
    [ "$(reg expr.txt r4)" = "$(printf %08x $(((0x$counter + 2) << 1)))" ] &&
    [ "$(reg expr.txt r5) $(reg expr.txt r6) $(reg expr.txt r7)" = "00000001 0000000f 00000001" ]'
check "setting counter and reading it back, then writing at &counter, did not work" \
    '[ "$(reg expr.txt r8)" = "000004d2" ] && [ "$(memory expr.txt)" = "$counter  55 00 00 00" ]'
check "print did not show values in each format" \
    'grep -qF "values 0x55 -1 A \\x07" "$work/brk.log" && grep -qF "more \"ABC\" 1.5 {braces} 85" "$work/brk.log"'
check "print did not name a format it lacks" 'grep -q "\"q\" is not a format: use u, d, x, c, s or f\.$" "$work/brk.log"'
check "a condition with = did not say to compare with ==" 'grep -q "if counter = 5: Compare with ==, not =\.$" "$work/brk.log"'
check "a hex number without 0x was not named" 'grep -q "\"1f\" is not a number: hex numbers start with 0x\.$" "$work/brk.log"'
check "an unknown name in a message was not named" 'grep -q "There is no register or symbol \"nosuch\"\.$" "$work/brk.log"'

# Loading the names again sets every stop again from the command that would set it, which must give
# each one back as it was. The machine is halted so that no stop is hit between the two lists.
cat >"$work/again.pcs" <<EOF
debug halt
debug break count if counter == 30 core 0 after 2 once disabled log "quoted {counter:x}"
debug break main+0xe
debug watch counter changes log
debug watch &release 2 read =0x5 core 1 after 3
debug on sd-write 10 20 once
debug on sd-read 7
debug on net-connect example.com:80 disabled
debug on fault core 0 log
debug on stack-overflow core 0 after 1
debug on stack-overflow main+0x20001000 core 1 log
debug on null-pointer core 1 once
debug on stack-overflow core 1
debug stops
debug symbols $elf
debug stops
quit 0
EOF
timeout 60 "$picocalc_sim" --headless --flash none --no-card --board "$board" --timeout 30 \
    ${PICOCALC_SIM_ROM:+--rom "$PICOCALC_SIM_ROM"} --script "$work/again.pcs" "$elf" >"$work/again-out.log" 2>"$work/again.log"
tr -d '\r' <"$work/again.log" | sed -n 's/^\[picocalc-sim\] \([0-9][0-9]*: .*\)/\1/p' >"$work/again.txt"
check "setting the stops again from their commands changed them: $(cat "$work/again.txt")" \
    '[ "$(wc -l <"$work/again.txt")" -eq 22 ] && [ "$(sed -n 1,11p "$work/again.txt")" = "$(sed -n 12,22p "$work/again.txt")" ]'
check "a stack stop was set on core 1, whose stack this firmware's names give no size" \
    'tr -d "\r" <"$work/again.log" | grep -q "debug on stack-overflow core 1: The firmware.s names give no stack here"'

if [ -n "$ftpserver" ]; then
    mkdir "$work/card"
    cat >"$work/card/ftpsrv.ini" <<'EOF'
[ftp]
enabled = on
port = 21
passive = 50000-50015
user = picocalc
password = sim
[wifi]
ssid = PicoCalc-CI
password = ci-password
country = US
EOF
    cat >"$work/net.pcs" <<EOF
debug on sd-read log
debug on sd-write log
debug on net-connect 10.0.2.2
debug wait 170000
debug dump $work/connect.txt
debug events $work/events.txt
debug off all
debug run
wait 3000
quit 0
EOF
    "$mkcard" "$work/sd.img" "$work/card" >/dev/null || exit 1
    port=21121
    timeout 200 "$picocalc_sim" --headless --flash none --card "$work/sd.img" ${PICOCALC_SIM_ROM:+--rom "$PICOCALC_SIM_ROM"} \
        --wifi-ap PicoCalc-CI:ci-password --forward "$port:21" --timeout 190 --script "$work/net.pcs" "$ftpserver" \
        >"$work/net.log" 2>&1 &
    pid=$!
    # A passive upload writes to the card; then, in active mode, the firmware connects to the
    # client for the listing.
    timeout 190 python3 -I - "$port" >"$work/ftp.log" 2>&1 <<'EOF'
import ftplib, io, sys, time
port = int(sys.argv[1])
deadline = time.time() + 150
while True:
    try:
        ftp = ftplib.FTP()
        ftp.connect("127.0.0.1", port, timeout=60)
        break
    except (OSError, EOFError, ftplib.Error):
        if time.time() > deadline:
            sys.exit("no FTP server answered on port %d" % port)
        time.sleep(1)
ftp.login("picocalc", "sim")
ftp.storbinary("STOR stops.txt", io.BytesIO(b"stops test\n" * 400))
ftp.set_pasv(False)
print("active listing:", ftp.nlst())
ftp.quit()
EOF
    client=$?
    wait "$pid"
    for f in connect.txt events.txt; do
        [ -f "$work/$f" ] && tr -d '\r' <"$work/$f" >"$work/$f.lf" && mv "$work/$f.lf" "$work/$f"
    done
    name=$(basename "$ftpserver")
    check "the FTP client failed against $name: $(tail -1 "$work/ftp.log")" '[ $client -eq 0 ]'
    check "$name did not halt at its connect to the client: $(first connect.txt 2>/dev/null)" \
        'first connect.txt | grep -q "halted: TCP connect to 10\.0\.2\.2:[0-9]*$"'
    check "$name's SD card reads and writes were not logged before the connect" \
        'grep -q "SD card: read block [0-9]*$" "$work/events.txt" && grep -q "SD card: wrote block [0-9]*$" "$work/events.txt" &&
        tail -1 "$work/events.txt" | grep -q "TCP connect to 10\.0\.2\.2:"'
fi

if [ -n "$fail" ]; then
    for f in err.log brk.log; do
        echo "    --- $f"
        sed 's/^/    /' "$work/$f"
    done
    exit 1
fi
echo "ok   stops on $board${ftpserver:+ and $(basename "$ftpserver")}"

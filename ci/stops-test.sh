#!/bin/sh
# Sets the debugger's stops from a script on tests/gdb's build, and fails unless: a write watch on
# counter halts core 0 after count() stores it, naming the old and new values; the same watch set to
# log lets the firmware run and logs each write; a read watch on release halts where main() reads
# it; a watch for a value halts on the write that stores it; and a fault stop halts with the
# HardFault that a branch to unmapped memory raises. Given an ftpserver UF2 for a W board as well,
# it fails unless SD card reads and writes are logged and an active-mode FTP transfer, for which the
# firmware connects to the host, halts the machine at the connect.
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
debug write counter 0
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

[ -n "$fail" ] && exit 1
echo "ok   stops on $board${ftpserver:+ and $(basename "$ftpserver")}"

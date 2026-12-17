#!/bin/sh
# Checks the debugger window's disassembler: each spot check in tests/disasm/cases.txt against its
# text, then every 16-bit encoding, 200,000 pseudo-random 32-bit ones, IT blocks and the RP2350 boot
# ROMs against the digests of output that matched GNU objdump when tests/disasm/objdump-check.py
# wrote them.
#   ci/disasm-test.sh PICOCALC_SIM_DISASM_DUMP
set -u
dump=$1
src=$(cd "$(dirname "$0")/.." && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
status=0

# The Windows build writes CRLF line endings, which would change the digests.
"$dump" --cases "$src/tests/disasm/cases.txt" | tr -d '\r' >"$work/cases.log"
if grep -q '^FAIL' "$work/cases.log" || ! grep -q ' 0 failed$' "$work/cases.log"; then
    echo "FAIL spot checks"
    sed 's/^/    /' "$work/cases.log"
    status=1
else
    echo "ok   $(tail -1 "$work/cases.log")"
fi

while read -r digest name; do
    case $name in
        v6m-*) set -- --v6m ;;
        *) set -- ;;
    esac
    case $name in
        *-all16) set -- "$@" --gen all16 ;;
        *-random32) set -- "$@" --gen random32 ;;
        *-it) set -- "$@" --gen it ;;
        v8m-rom-a2) set -- "$@" "$src/roms/rp2350/A2/bootrom-combined.bin" ;;
        v8m-rom-a4) set -- "$@" "$src/roms/rp2350/A4/bootrom-combined.bin" ;;
        *) echo "FAIL $name: unknown set"; status=1; continue ;;
    esac
    got=$("$dump" "$@" | tr -d '\r' | sha256sum | cut -d' ' -f1)
    if [ "$got" = "$digest" ]; then
        echo "ok   $name"
    else
        echo "FAIL $name: output changed; run tests/disasm/objdump-check.py to compare it with objdump"
        status=1
    fi
done <"$src/tests/disasm/digests.txt"
exit $status

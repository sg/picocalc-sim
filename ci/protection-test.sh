#!/bin/sh
# Runs tests/protection's self-checking test of stack limits, unprivileged code, the MPU, faults on
# exception frames and exclusive accesses as native code, then on the block handlers and stepping
# one instruction at a time, and fails unless every check it prints over UART0 passes in each run
# and the three end in the same state.
#   ci/protection-test.sh PICOCALC_SIM UF2
set -u
picocalc_sim=$1
uf2=$2
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

status=0
first=
for engine in native blocks step; do
    case $engine in
        native) set -- ;;
        blocks) set -- PICOCALC_SIM_NO_JIT=1 ;;
        step) set -- PICOCALC_SIM_NO_BLOCKS=1 ;;
    esac
    # The ROM takes about a second to launch a RAM image after its boot checks.
    env "$@" PICOCALC_SIM_STOP_AT_MS=3000 timeout 120 "$picocalc_sim" --headless --unthrottled --console --trace --protection \
        --flash none --no-card "$uf2" >"$work/out.log" 2>"$work/err.log"
    rc=$?
    summary=$(grep '^PROT ' "$work/out.log")
    digest=$(grep -o 'state digest .*' "$work/err.log")
    if [ $rc -ne 0 ] || [ "${summary#PROT PASS}" = "$summary" ] || grep -q '^FAIL\|UNEXPECTED' "$work/out.log"; then
        echo "FAIL $(basename "$uf2") ($engine): ${summary:-no result (exit $rc)}"
        sed 's/^/    /' "$work/out.log" "$work/err.log"
        status=1
    elif [ -n "$first" ] && [ "$digest" != "$first" ]; then
        echo "FAIL $(basename "$uf2") ($engine): ended with $digest, native code with $first"
        status=1
    else
        echo "ok   $(basename "$uf2") ($engine: ${summary#PROT PASS: })"
    fi
    [ -n "$first" ] || first=$digest
done
exit $status

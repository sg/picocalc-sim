#!/bin/sh
# Runs the check of the card image code that picocalc-sim-mkcard and the window's SD card files share.
#   ci/cardimg-test.sh PICOCALC_SIM_CARDIMG_TEST
set -eu
test_prog=$1
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
"$test_prog" "$work"

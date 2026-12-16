#!/bin/sh
# Downloads the Pico 2, Pico 2 W, Pimoroni Plus 2 W, Pico and Pico W UF2s from each firmware
# project's latest release: pcsh's at API_URL, the others' on GitHub. Fails if a release cannot be
# read, holds none of those UF2s, or a download fails.
#   ci/fetch-firmware.sh API_URL OWNER DEST_DIR
set -eu
api=$1
owner=$2
dest=$3
mkdir -p "$dest"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

for repo in "$api/repos/$owner/pcsh" https://api.github.com/repos/sg/picocalc_lua \
            https://api.github.com/repos/sg/picocalc-z80 https://api.github.com/repos/sg/picocalc-ftpserver; do
    if ! curl -sSf -o "$work/release.json" "$repo/releases/latest"; then
        echo "cannot read the latest release of $repo" >&2
        exit 1
    fi
    if ! python3 -I -c '
import json, re, sys
for a in json.load(open(sys.argv[1]))["assets"]:
    if re.search(r"-(pico2|pico2w|pim2w|pico|picow)-[^-]+\.uf2$", a["name"]):
        print(a["browser_download_url"])' "$work/release.json" >"$work/urls.txt" || [ ! -s "$work/urls.txt" ]; then
        echo "the latest release of $repo has no UF2 for the boards" >&2
        exit 1
    fi
    # Read from a file rather than a pipe, so that a failed download stops the script.
    while read -r url; do
        curl -sSfL -o "$dest/${url##*/}" "$url"
        echo "fetched ${url##*/}"
    done <"$work/urls.txt"
done

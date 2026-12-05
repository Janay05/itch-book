#!/usr/bin/env bash
# Download one NASDAQ TotalView-ITCH 5.0 sample day and decompress it.
# Usage: scripts/fetch_data.sh [MMDDYYYY] [dir]   (default 01302019, ./data)
# The compressed file is about 4.5 GB; the decompressed file is several times larger.
# gzip's own CRC check (gzip -t) verifies the download.
set -euo pipefail
day="${1:-01302019}"
dir="${2:-data}"
url="https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/${day}.NASDAQ_ITCH50.gz"
mkdir -p "$dir"
cd "$dir"
curl -fSL --retry 10 -C - -o "${day}.NASDAQ_ITCH50.gz" "$url"
gzip -t "${day}.NASDAQ_ITCH50.gz"
gzip -dc "${day}.NASDAQ_ITCH50.gz" > "${day}.NASDAQ_ITCH50"
ls -l "${day}.NASDAQ_ITCH50"

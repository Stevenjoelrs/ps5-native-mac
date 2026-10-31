#!/bin/sh
# Regenerate PRX_AUDIT.md from the scanner output and the hand-written head/tail.
set -e
cd "$(dirname "$0")/.."
python3 tools/prx_scan.py anyps5-ref/core/libs/prx > tools/prx_scan.json
python3 tools/prx_table.py tools/prx_scan.json > tools/prx_table.md
cat PRX_AUDIT_HEAD.md tools/prx_table.md PRX_AUDIT_TAIL.md > PRX_AUDIT.md

#!/usr/bin/env bash
# Host-side tests: the DSP (native gcc + sanitizers) and the UI (node).
set -eo pipefail
REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$REPO_ROOT"
mkdir -p build

echo "=== DSP ==="
gcc -std=c11 -g -fsanitize=address,undefined -Wall -Isrc/dsp \
    tests/dsp_test.c -o build/dsp_test -lm -lpthread
build/dsp_test

echo "=== Knobs ==="
node tests/knobs_test.mjs

echo "=== UI ==="
node tests/ui_smoke.mjs | tail -1

# Move references (docs/PLAN.md step 4, "When an effect is done"): plugin.c
# against Move's recorded curves, held in the private fxlab toolkit checked
# out next to this repo (or at $FXLAB_DIR). Skipped without it or its venv.
echo "=== Move references ==="
FXLAB_DIR="${FXLAB_DIR:-$REPO_ROOT/../livechopper-fxlab}"
if [ -x "$FXLAB_DIR/build/.venv/bin/python" ]; then
    LIVECHOPPER_REPO="$REPO_ROOT" "$FXLAB_DIR/check.sh"
else
    echo "skipped: no fxlab toolkit with its venv at $FXLAB_DIR"
fi

#!/usr/bin/env bash
# Build the SQ-4 MasterBus (juce/source/seq/dsp/MasterBus.h) to one standalone .wasm
# for src/seq/master-worklet-wasm.js.
set -euo pipefail
cd "$(dirname "$0")/.."
OUT=src/seq/wasm/sq4-master.wasm
mkdir -p "$(dirname "$OUT")"
SRC=(
  juce/source/seq/wasm/master_wasm.cpp
  juce/source/dsp/Fx.cpp
)
EXPORTS="__initialize,$(grep -o '^SQM_EXPORT [^(]*' juce/source/seq/wasm/master_wasm.cpp | awk '{print "_"$NF}' | sed 's/^_\*/_/' | paste -sd, -)"
em++ -std=c++20 -O3 -flto -fno-exceptions -fno-rtti -DNDEBUG \
  -I juce/source \
  --no-entry -sSTANDALONE_WASM=1 \
  -sFILESYSTEM=0 -sALLOW_MEMORY_GROWTH=0 -sINITIAL_MEMORY=16MB -sSTACK_SIZE=512KB \
  -sMALLOC=emmalloc -sSUPPORT_LONGJMP=0 \
  -sEXPORTED_FUNCTIONS="$EXPORTS" \
  "${SRC[@]}" -o "$OUT"
ls -l "$OUT" | awk '{print "sq4-master.wasm", $5, "bytes"}'
gzip -9c "$OUT" | wc -c | awk '{print "gzipped", $1, "bytes"}'

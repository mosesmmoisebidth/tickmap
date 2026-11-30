#!/usr/bin/env bash
# Builds web/build/tickmap.wasm (the C++ core) and web/build/kernels.wasm (hand-written
# WebAssembly text). Needs Emscripten on PATH (source emsdk_env.sh).
set -euo pipefail
cd "$(dirname "$0")/.."
mkdir -p web/build

EXPORTS=$(grep -oE 'API [^(]* (tm_[a-z0-9_]+)\(' core/wasm_api.cpp | grep -oE 'tm_[a-z0-9_]+' | sed 's/^/_/' | sort -u | paste -sd, -)

em++ core/wasm_api.cpp -o web/build/tickmap.wasm \
  -std=c++20 -O3 -msimd128 -mbulk-memory -fno-exceptions -fno-rtti -flto \
  -sSTANDALONE_WASM=1 --no-entry \
  -sALLOW_MEMORY_GROWTH=1 -sINITIAL_MEMORY=64MB -sMAXIMUM_MEMORY=4GB -sSTACK_SIZE=1MB \
  -sERROR_ON_UNDEFINED_SYMBOLS=1 \
  -sEXPORTED_FUNCTIONS="${EXPORTS},_malloc,_free"

# Hand-written SIMD kernels in the WebAssembly text format, assembled by binaryen.
WASM_AS="${WASM_AS:-$(command -v wasm-as || echo "$(dirname "$(command -v emcc)")/../bin/wasm-as")}"
"$WASM_AS" --enable-simd core/asm/kernels.wat -o web/build/kernels.wasm

ls -la web/build/*.wasm

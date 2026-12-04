#!/usr/bin/env bash
# Run from repository root in the same devShell as the staged worker.
set -eu
s=$(cd "${1:?upstream checkout}" && pwd)
mkdir -p "${2:?independent build directory}"
b=$(cd "$2" && pwd)
test "$(git -C "$s" rev-parse HEAD)" = 7bee43349f06c1ba979b1e36fb2a3e914ae24ab0
test -z "$(git -C "$s" status --porcelain --untracked-files=no)"
cmake -S "$s" -B "$b" -G Ninja -DCMAKE_BUILD_TYPE=Release -DGGML_NATIVE=OFF -DENABLE_COREML="${ENABLE_COREML:-OFF}" \
  -DLLAMA_OPENSSL=OFF -DLLAMA_BUILD_TESTS=OFF -DLLAMA_BUILD_SERVER=OFF -DLLAMA_BUILD_EXAMPLES=OFF
cmake --build "$b" --target llama-omni-perf-duplex --parallel 8
/usr/bin/c++ -O3 -DNDEBUG -std=c++17 -mmacosx-version-min=14.0 \
  -DGGML_USE_METAL -DGGML_USE_CPU -DGGML_USE_BLAS -DGGML_SHARED -DGGML_BACKEND_SHARED -DLLAMA_SHARED \
  -I"$s/common" -I"$s/vendor" -I"$s/include" -I"$s/ggml/include" -I"$s/tools/omni" \
  verification/duplex-ab/upstream.cpp -L"$b/bin" -Wl,-rpath,"$b/bin" -lomni -lllama-common -lllama \
  -o "$b/stock-client"

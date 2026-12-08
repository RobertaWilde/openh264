#!/usr/bin/env bash
# Build and run the GOP reorganization verification suite.
# - gop_reorg_check: C++ assertions for the table contract, the four required
#   boundary cases and the 10000-frame / 500 ms performance gate.
# - gop_reorg_c_smoke: C-only compile and C ABI smoke test.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/../.." && pwd)"

CXX="${CXX:-g++}"
CC="${CC:-gcc}"
STD_CXX="${STD_CXX:--std=c++17}"
WARN_FLAGS="-Wall -Wextra -Werror"
BUILD_DIR="${BUILD_DIR:-/tmp/gop_reorg_check_build}"
mkdir -p "${BUILD_DIR}"

echo "== [1/2] C++ boundary + performance checks =="
${CXX} ${STD_CXX} ${WARN_FLAGS} -O2 \
  -I"${ROOT_DIR}/codec/common/inc" \
  "${SCRIPT_DIR}/gop_reorg_check.cpp" \
  "${ROOT_DIR}/codec/common/src/gop_reorg.cpp" \
  -o "${BUILD_DIR}/gop_reorg_check"
"${BUILD_DIR}/gop_reorg_check"

echo "== [2/2] C ABI smoke test =="
"${CXX}" -std=c++17 -Wall -Wextra -O2 \
  -I"${ROOT_DIR}/codec/common/inc" \
  -c "${ROOT_DIR}/codec/common/src/gop_reorg.cpp" \
  -o "${BUILD_DIR}/gop_reorg.o"
${CC} -std=c11 -Wall -Wextra -Werror -O2 \
  -I"${ROOT_DIR}/codec/common/inc" \
  -c "${SCRIPT_DIR}/gop_reorg_c_smoke.c" \
  -o "${BUILD_DIR}/gop_reorg_c_smoke.o"
${CXX} -o "${BUILD_DIR}/gop_reorg_c_smoke" \
  "${BUILD_DIR}/gop_reorg_c_smoke.o" "${BUILD_DIR}/gop_reorg.o" \
  -lstdc++ -lpthread
"${BUILD_DIR}/gop_reorg_c_smoke"

echo "== all GOP reorganization checks passed =="

#!/usr/bin/env bash
# build-macos.sh — 拉依赖 + 配置 + 构建 + ctest + 导出闸 + 无头 smoke
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
NO_FETCH=0
for arg in "$@"; do
  case "$arg" in
    --no-fetch) NO_FETCH=1 ;;
    *) echo "未知参数：$arg" >&2; exit 2 ;;
  esac
done

if [[ $NO_FETCH -eq 0 ]]; then
  bash "$ROOT/scripts/fetch-macos-deps"
fi

echo "[build] uname=$(uname -m) macOS=$(sw_vers -productVersion) cmake=$(cmake --version | head -1)"
cmake -S "$ROOT/catcher/macos" -B "$ROOT/build/macos" -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build "$ROOT/build/macos"
ctest --test-dir "$ROOT/build/macos" --output-on-failure
bash "$ROOT/scripts/check-exports-macos.sh" "$ROOT/build/macos"

DEMO="$ROOT/build/macos/bin/catcher-demo.app/Contents/MacOS/catcher-demo"
SAMPLE="$ROOT/build/macos/bin/catcher-sample.app/Contents/MacOS/catcher-sample"
"$DEMO" --headless --help >/dev/null
"$SAMPLE" --help >/dev/null
if "$DEMO" --headless --definitely-unknown >/dev/null 2>&1; then
  echo "[build] ❌ 未知参数应返回非 0" >&2; exit 1
fi
echo "[build] PASS"

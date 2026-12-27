#!/usr/bin/env bash
# check-exports-macos.sh — 导出闸：逐 slice 用 nm -gU 与公开头声明 1:1（arm64 + x86_64）
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD="${1:-$ROOT/build/macos}"
CAT_LIB="$BUILD/lib/libcatcher.dylib"
UI_LIB="$BUILD/lib/libcatcher_ui.dylib"
REQUIRED_ARCHS="arm64 x86_64"

fail=0

check_one() {
  local lib="$1" label="$2" pattern="$3"; shift 3
  local expected actual extra arch archs count
  expected="$(cat "$@" | grep -E '^CATCHER_(UI_)?API[[:space:]]' \
      | grep -oE 'catcher_[a-z0-9_]+[[:space:]]*\(' \
      | sed -E 's/[[:space:]]*\($//' | sort -u)"
  count="$(echo "$expected" | grep -c .)"
  echo "[exports] $label: 头文件 $count 个"
  for arch in $REQUIRED_ARCHS; do
    archs="$(lipo -archs "$lib" 2>/dev/null || true)"
    if ! printf '%s\n' "$archs" | grep -qw "$arch"; then
      echo "[exports] ❌ $label 缺 $arch slice（archs: ${archs:-?}）" >&2
      fail=1
      continue
    fi
    actual="$(nm -gU -arch "$arch" "$lib" | awk '{print $NF}' | grep -E "$pattern" | sed 's/^_//' | sort -u)"
    echo "[exports] $label[$arch]: 头文件 $count 个，dylib $(echo "$actual" | grep -c .) 个"
    if ! diff -u <(echo "$expected") <(echo "$actual"); then
      echo "[exports] ❌ $label[$arch] 导出集与头文件不一致" >&2
      fail=1
    fi
    # 非本库导出前缀的全局符号一律拒绝（UI 库不能漏放 _catcher_* 符号）
    extra="$(nm -gU -arch "$arch" "$lib" | awk '{print $NF}' | grep -E '^_' \
        | grep -Ev '^__mh_' | grep -Ev "$pattern" || true)"
    if [[ -n "$extra" ]]; then
      echo "[exports] ❌ $label[$arch] 有非 catcher 导出符号：" >&2
      echo "$extra" >&2
      fail=1
    fi
  done
}

check_one "$CAT_LIB" "libcatcher" '^_catcher_' "$ROOT/catcher/sdk/include/catcher.h"
check_one "$UI_LIB" "libcatcher_ui" '^_catcher_ui_' \
  "$ROOT/catcher/ui/include/catcher_ui.h" "$ROOT/catcher/ui/include/catcher_ui_macos.h"

if [[ $fail -ne 0 ]]; then exit 1; fi
echo "[exports] PASS"

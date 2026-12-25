#!/usr/bin/env bash
# check-exports-macos.sh — 导出闸：nm -gU 与公开头声明 1:1
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD="${1:-$ROOT/build/macos}"
CAT_LIB="$BUILD/lib/libcatcher.dylib"
UI_LIB="$BUILD/lib/libcatcher_ui.dylib"

fail=0

check_one() {
  local lib="$1" label="$2" pattern="$3"; shift 3
  local expected actual extra
  expected="$(cat "$@" | grep -E '^CATCHER_(UI_)?API[[:space:]]' \
      | grep -oE 'catcher_[a-z0-9_]+[[:space:]]*\(' \
      | sed -E 's/[[:space:]]*\($//' | sort -u)"
  actual="$(nm -gU "$lib" | awk '{print $NF}' | grep -E "$pattern" | sed 's/^_//' | sort -u)"
  echo "[exports] $label: 头文件 $(echo "$expected" | grep -c . ) 个，dylib $(echo "$actual" | grep -c . ) 个"
  if ! diff -u <(echo "$expected") <(echo "$actual"); then
    echo "[exports] ❌ $label 导出集与头文件不一致" >&2
    fail=1
  fi
  extra="$(nm -gU "$lib" | awk '{print $NF}' | grep -E '^_' | grep -Ev '^(__mh_|_catcher_)' || true)"
  if [[ -n "$extra" ]]; then
    echo "[exports] ❌ $label 有非 catcher 导出符号：" >&2
    echo "$extra" >&2
    fail=1
  fi
}

check_one "$CAT_LIB" "libcatcher" '^_catcher_' "$ROOT/catcher/sdk/include/catcher.h"
check_one "$UI_LIB" "libcatcher_ui" '^_catcher_ui_' \
  "$ROOT/catcher/ui/include/catcher_ui.h" "$ROOT/catcher/ui/include/catcher_ui_macos.h"

if [[ $fail -ne 0 ]]; then exit 1; fi
echo "[exports] PASS"

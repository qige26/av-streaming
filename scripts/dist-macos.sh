#!/usr/bin/env bash
# dist-macos.sh — 产出 dist/macOS（dylib/头文件/.app/配置样例/README），ad-hoc 签名
# 交付物是单份 universal2（arm64 + x86_64）；安装名/rpath 编辑逐 slice 进行，避免依赖 fat 工具语义。
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD="${BUILD_DIR:-$ROOT/build/macos}"
DIST="$ROOT/dist/macOS"
DYLIB_NAMES="libavcodec.62.dylib libavutil.60.dylib libswscale.9.dylib libcrypto.3.dylib libssl.3.dylib libopus.0.dylib"
PACKAGE_DYLIBS="libcatcher.dylib libcatcher_ui.dylib $DYLIB_NAMES"
REQUIRED_ARCHS="arm64 x86_64"

if [[ ! -f "$BUILD/lib/libcatcher.dylib" ]]; then
  bash "$ROOT/scripts/build-macos.sh"
fi

TMP="$(mktemp -d "${TMPDIR:-/tmp}/catcher-dist.XXXXXX")"
trap 'rm -rf "$TMP"' EXIT

rm -rf "$DIST"
mkdir -p "$DIST/lib" "$DIST/include" "$DIST/app" "$DIST/config"

cp "$ROOT/catcher/sdk/include/catcher.h" "$DIST/include/"
cp "$ROOT/catcher/ui/include/catcher_ui.h" "$ROOT/catcher/ui/include/catcher_ui_macos.h" "$DIST/include/"
cp "$BUILD/lib/libcatcher.dylib" "$BUILD/lib/libcatcher_ui.dylib" "$DIST/lib/"
for f in $DYLIB_NAMES; do
  cp "$ROOT/.deps/macos/lib/$f" "$DIST/lib/"
done
cp "$ROOT/macos/demo/catcher.conf.example" "$DIST/config/"
if [[ -f "$ROOT/docs/macOS-SDK-接入指南.md" ]]; then
  cp "$ROOT/docs/macOS-SDK-接入指南.md" "$DIST/README.md"
elif [[ -f "$ROOT/macos/README.md" ]]; then
  cp "$ROOT/macos/README.md" "$DIST/README.md"
fi

require_universal() {
  local f="$1" archs arch rc=0
  archs="$(lipo -archs "$f" 2>/dev/null || true)"
  for arch in $REQUIRED_ARCHS; do
    if ! printf '%s\n' "$archs" | grep -qw "$arch"; then
      echo "[dist] ❌ $f 缺 $arch slice（archs: ${archs:-?}）" >&2
      rc=1
    fi
  done
  return $rc
}

# 对 fat 文件逐 slice 应用 $2（函数名，参数为 thin 文件路径），再 lipo -create 合并回原路径；
# 用 cat 覆盖保留原文件权限/inode。
edit_slices() {
  local f="$1" fn="$2" arch parts_file
  require_universal "$f" || { echo "[dist] ❌ $f 不是 universal2，无法逐 slice 处理" >&2; exit 1; }
  mkdir -p "$TMP/parts"
  parts_file="$TMP/parts/list"
  : > "$parts_file"
  for arch in $REQUIRED_ARCHS; do
    local part="$TMP/parts/$arch/$(basename "$f")"
    mkdir -p "$TMP/parts/$arch"
    lipo "$f" -thin "$arch" -output "$part"
    "$fn" "$part"
    echo "$part" >> "$parts_file"
  done
  local -a parts
  parts=()
  while IFS= read -r part; do parts+=("$part"); done < "$parts_file"
  lipo -create "${parts[@]}" -output "$TMP/merged"
  cat "$TMP/merged" > "$f"
  rm -rf "$TMP/parts" "$TMP/merged"
}

strip_build_rpaths() {
  local f="$1"
  local rp
  while IFS= read -r rp; do
    [[ -z "$rp" ]] && continue
    case "$rp" in
      @loader_path*|@executable_path*) ;;
      *) install_name_tool -delete_rpath "$rp" "$f" 2>/dev/null || true ;;
    esac
  done < <(otool -l "$f" | awk '/cmd LC_RPATH/{inr=1; next} inr && /path /{print $2; inr=0}')
}

normalize_dylib_slice() {
  local f="$1" base
  base="$(basename "$f")"
  install_name_tool -id "@rpath/$base" "$f"
  local dep dbase
  while IFS= read -r dep; do
    [[ -z "$dep" ]] && continue
    dbase="$(basename "$dep")"
    case " $PACKAGE_DYLIBS " in
      *" $dbase "*) [[ "$dep" == "@rpath/$dbase" ]] || install_name_tool -change "$dep" "@rpath/$dbase" "$f" || true ;;
    esac
  done < <(otool -L "$f" | awk 'NR>1 {print $1}')
  otool -l "$f" | grep "@loader_path" >/dev/null || install_name_tool -add_rpath "@loader_path" "$f" || true
  strip_build_rpaths "$f"
}

normalize_exe_slice() {
  local f="$1" dep dbase
  while IFS= read -r dep; do
    [[ -z "$dep" ]] && continue
    dbase="$(basename "$dep")"
    case " $PACKAGE_DYLIBS " in
      *" $dbase "*) [[ "$dep" == "@rpath/$dbase" ]] || install_name_tool -change "$dep" "@rpath/$dbase" "$f" || true ;;
    esac
  done < <(otool -L "$f" | awk 'NR>1 {print $1}')
  otool -l "$f" | grep "@executable_path/../Frameworks" >/dev/null || \
    install_name_tool -add_rpath "@executable_path/../Frameworks" "$f" || true
  strip_build_rpaths "$f"
}

# 逐 slice 复核 ID/依赖/rpath；$2 = lib（库）| app（app 可执行文件）
verify_macho() {
  local f="$1" kind="$2" base arch dep dbase rp allowed_rpath rc=0 seen
  base="$(basename "$f")"
  require_universal "$f" || return 1
  for arch in $REQUIRED_ARCHS; do
    if [[ "$kind" == "lib" ]]; then
      local id
      id="$(otool -arch "$arch" -D "$f" | awk 'NF && $0 !~ /:$/ {print $1}' | tail -1)"
      if [[ "$id" != "@rpath/$base" ]]; then
        echo "[dist] ❌ $f[$arch] ID 为 ${id:-?}，期望 @rpath/$base" >&2
        rc=1
      fi
    fi
    while IFS= read -r dep; do
      [[ -z "$dep" ]] && continue
      case "$dep" in
        /usr/lib/*|/System/*) ;;
        @rpath/*)
          dbase="${dep#@rpath/}"
          case " $PACKAGE_DYLIBS " in
            *" $dbase "*) ;;
            *) echo "[dist] ❌ $f[$arch] 依赖未随包的 dylib：$dep" >&2; rc=1 ;;
          esac
          ;;
        *) echo "[dist] ❌ $f[$arch] 依赖不是 @rpath/系统路径：$dep" >&2; rc=1 ;;
      esac
    done < <(otool -arch "$arch" -L "$f" | awk 'NR>1 {print $1}')
    if [[ "$kind" == "app" ]]; then allowed_rpath="@executable_path/../Frameworks"; else allowed_rpath="@loader_path"; fi
    seen=0
    while IFS= read -r rp; do
      [[ -z "$rp" ]] && continue
      if [[ "$rp" == "$allowed_rpath" ]]; then
        seen=1
      else
        echo "[dist] ❌ $f[$arch] 残留 rpath：$rp" >&2
        rc=1
      fi
    done < <(otool -arch "$arch" -l "$f" | awk '/cmd LC_RPATH/{inr=1; next} inr && /path /{print $2; inr=0}')
    if [[ $seen -ne 1 ]]; then
      echo "[dist] ❌ $f[$arch] 缺 rpath：$allowed_rpath" >&2
      rc=1
    fi
  done
  return $rc
}

for f in "$DIST/lib/"*.dylib; do
  edit_slices "$f" normalize_dylib_slice
  verify_macho "$f" lib || { echo "[dist] ❌ 库校验失败：$f" >&2; exit 1; }
done

for app_name in catcher-demo catcher-sample; do
  src="$BUILD/bin/$app_name.app"
  if [[ ! -d "$src" ]]; then echo "[dist] 缺少 $src" >&2; exit 1; fi
  app="$DIST/app/$app_name.app"
  cp -R "$src" "$app"
  mkdir -p "$app/Contents/Frameworks"
  for f in "$DIST/lib/"*.dylib; do
    cp "$f" "$app/Contents/Frameworks/"
  done
  exe="$app/Contents/MacOS/$app_name"
  edit_slices "$exe" normalize_exe_slice
  verify_macho "$exe" app || { echo "[dist] ❌ 可执行文件校验失败：$exe" >&2; exit 1; }
  for f in "$app/Contents/Frameworks/"*.dylib; do
    verify_macho "$f" lib || { echo "[dist] ❌ Frameworks 校验失败：$f" >&2; exit 1; }
    codesign --force --sign - "$f" >/dev/null
  done
  codesign --force --deep --sign - "$app" >/dev/null
  codesign --verify --deep --strict "$app"
done

for f in "$DIST/lib/"*.dylib; do
  codesign --force --sign - "$f" >/dev/null
  codesign --verify --strict "$f"
done

echo "[dist] 产物："
find "$DIST" -maxdepth 4 -type f | sort
echo "[dist] slice 检查："
for f in "$DIST/lib/"*.dylib "$DIST/app/"*/Contents/MacOS/* "$DIST/app/"*/Contents/Frameworks/*.dylib; do
  require_universal "$f" || { echo "[dist] ❌ $f 非 universal2" >&2; exit 1; }
  echo "[dist] $(basename "$f") archs: $(lipo -archs "$f")"
done
echo "[dist] 依赖检查："
otool -arch arm64 -L "$DIST/lib/libcatcher_ui.dylib" | sed -n '1,12p'
otool -arch x86_64 -L "$DIST/lib/libcatcher_ui.dylib" | sed -n '1,12p'
otool -arch arm64 -L "$DIST/app/catcher-demo.app/Contents/MacOS/catcher-demo" | sed -n '1,12p'
otool -arch x86_64 -L "$DIST/app/catcher-demo.app/Contents/MacOS/catcher-demo" | sed -n '1,12p'

echo "[dist] dist smoke："
"$DIST/app/catcher-demo.app/Contents/MacOS/catcher-demo" --headless --help >/dev/null
"$DIST/app/catcher-sample.app/Contents/MacOS/catcher-sample" --help >/dev/null
if "$DIST/app/catcher-demo.app/Contents/MacOS/catcher-demo" --headless --definitely-unknown >/dev/null 2>&1; then
  echo "[dist] ❌ 未知参数应返回非 0" >&2; exit 1
fi
echo "[dist] PASS"

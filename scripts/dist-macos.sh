#!/usr/bin/env bash
# dist-macos.sh — 产出 dist/macOS（dylib/头文件/.app/配置样例/README），ad-hoc 签名
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD="${BUILD_DIR:-$ROOT/build/macos}"
DIST="$ROOT/dist/macOS"
DYLIB_NAMES="libavcodec.62.dylib libavutil.60.dylib libswscale.9.dylib libcrypto.3.dylib libssl.3.dylib libopus.0.dylib"

if [[ ! -f "$BUILD/lib/libcatcher.dylib" ]]; then
  bash "$ROOT/scripts/build-macos.sh"
fi

rm -rf "$DIST"
mkdir -p "$DIST/lib" "$DIST/include" "$DIST/app" "$DIST/config"

cp "$ROOT/catcher/sdk/include/catcher.h" "$DIST/include/"
cp "$ROOT/catcher/ui/include/catcher_ui.h" "$ROOT/catcher/ui/include/catcher_ui_macos.h" "$DIST/include/"
cp "$BUILD/lib/libcatcher.dylib" "$BUILD/lib/libcatcher_ui.dylib" "$DIST/lib/"
for f in $DYLIB_NAMES; do
  cp "$ROOT/.deps/macos/lib/$f" "$DIST/lib/"
done
cp "$ROOT/catcher/samples/macos/demo/catcher.conf.example" "$DIST/config/"
if [[ -f "$ROOT/docs/macOS-SDK-接入指南.md" ]]; then
  cp "$ROOT/docs/macOS-SDK-接入指南.md" "$DIST/README.md"
elif [[ -f "$ROOT/catcher/macos/README.md" ]]; then
  cp "$ROOT/catcher/macos/README.md" "$DIST/README.md"
fi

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

normalize_dylib() {
  local f="$1"
  local base; base="$(basename "$f")"
  install_name_tool -id "@rpath/$base" "$f"
  local dep dbase
  while IFS= read -r dep; do
    [[ -z "$dep" ]] && continue
    dbase="$(basename "$dep")"
    case " libcatcher.dylib libcatcher_ui.dylib $DYLIB_NAMES " in
      *" $dbase "*) [[ "$dep" == "@rpath/$dbase" ]] || install_name_tool -change "$dep" "@rpath/$dbase" "$f" || true ;;
    esac
  done < <(otool -L "$f" | awk 'NR>1 {print $1}')
  otool -l "$f" | grep "@loader_path" >/dev/null || install_name_tool -add_rpath "@loader_path" "$f" || true
  strip_build_rpaths "$f"
}

for f in "$DIST/lib/libcatcher.dylib" "$DIST/lib/libcatcher_ui.dylib" "$DIST/lib/"*.dylib; do
  case "$(basename "$f")" in
    libcatcher.dylib|libcatcher_ui.dylib) normalize_dylib "$f" ;;
    *libavcodec*|*libavutil*|*libswscale*|*libcrypto*|*libssl*|*libopus*) normalize_dylib "$f" ;;
  esac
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
  # 把可执行文件的库引用规整到 @rpath，并加 Frameworks 搜索路径
  while IFS= read -r dep; do
    [[ -z "$dep" ]] && continue
    dbase="$(basename "$dep")"
    case " libcatcher.dylib libcatcher_ui.dylib $DYLIB_NAMES " in
      *" $dbase "*) [[ "$dep" == "@rpath/$dbase" ]] || install_name_tool -change "$dep" "@rpath/$dbase" "$exe" || true ;;
    esac
  done < <(otool -L "$exe" | awk 'NR>1 {print $1}')
  otool -l "$exe" | grep "@executable_path/../Frameworks" >/dev/null || \
    install_name_tool -add_rpath "@executable_path/../Frameworks" "$exe" || true
  strip_build_rpaths "$exe"
  for f in "$app/Contents/Frameworks/"*.dylib; do
    normalize_dylib "$f"
    codesign --force --sign - "$f" >/dev/null
  done
  codesign --force --deep --sign - "$app" >/dev/null
done

for f in "$DIST/lib/"*.dylib; do codesign --force --sign - "$f" >/dev/null; done

echo "[dist] 产物："
find "$DIST" -maxdepth 4 -type f | sort
echo "[dist] 依赖检查："
otool -L "$DIST/lib/libcatcher_ui.dylib" | sed -n '1,12p'
otool -L "$DIST/app/catcher-demo.app/Contents/MacOS/catcher-demo" | sed -n '1,12p'
echo "[dist] PASS"

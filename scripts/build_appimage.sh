#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
APPDIR="$ROOT/build/Folvo.AppDir"
DIST="$ROOT/dist"
OUT="$DIST/Folvo-x86_64.AppImage"
APPIMAGETOOL="${APPIMAGETOOL:-/tmp/appimagetool}"

if [[ ! -x "$APPIMAGETOOL" ]]; then
  echo "Downloading appimagetool..."
  curl -fsSL -o "$APPIMAGETOOL" \
    "https://github.com/AppImage/appimagetool/releases/download/continuous/appimagetool-x86_64.AppImage"
  chmod +x "$APPIMAGETOOL"
fi

echo "==> Building Folvo (Qt 6 Quick + CLI, Release)..."
cmake -S "$ROOT" -B "$ROOT/build-appimage" -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DFOLVO_BUILD_QT=ON \
  -DFOLVO_BUILD_GTK=OFF
cmake --build "$ROOT/build-appimage" -j"$(nproc)" --target folvo-qt folvo

echo "==> Preparing AppDir at $APPDIR..."
rm -rf "$APPDIR"
mkdir -p "$APPDIR/usr/bin" \
         "$APPDIR/usr/lib" \
         "$APPDIR/usr/plugins" \
         "$APPDIR/usr/qml" \
         "$APPDIR/usr/share/applications" \
         "$APPDIR/usr/share/icons/hicolor/scalable/apps" \
         "$APPDIR/usr/share/tesseract-ocr/5/tessdata" \
         "$DIST"

cp "$ROOT/build-appimage/folvo-qt" "$APPDIR/usr/bin/folvo-qt"
cp "$ROOT/build-appimage/folvo" "$APPDIR/usr/bin/folvo"
strip --strip-unneeded "$APPDIR/usr/bin/folvo-qt" "$APPDIR/usr/bin/folvo" || true

# Copy Qt 6 plugins and QML modules (Ubuntu/Debian/Fedora paths)
QT_PLUGINS=""
QT_QML=""
for d in /usr/lib/x86_64-linux-gnu/qt6/plugins /usr/lib64/qt6/plugins; do
  [[ -d "$d" ]] && QT_PLUGINS="$d" && break
done
for d in /usr/lib/x86_64-linux-gnu/qt6/qml /usr/lib64/qt6/qml; do
  [[ -d "$d" ]] && QT_QML="$d" && break
done

if [[ -n "$QT_PLUGINS" ]]; then
  for sub in platforms xcbglintegrations imageformats egldeviceintegrations platformthemes wayland-shell-integration wayland-graphics-integration-client; do
    if [[ -d "$QT_PLUGINS/$sub" ]]; then
      cp -a "$QT_PLUGINS/$sub" "$APPDIR/usr/plugins/"
    fi
  done
fi

if [[ -n "$QT_QML" ]]; then
  for mod in QtQuick QtQml QtCore; do
    if [[ -d "$QT_QML/$mod" ]]; then
      cp -a "$QT_QML/$mod" "$APPDIR/usr/qml/"
    fi
  done
fi

# Copy bundled offline OCR language pack if installed
for td in /usr/share/tesseract-ocr/5/tessdata/eng.traineddata /usr/share/tesseract/tessdata/eng.traineddata; do
  if [[ -f "$td" ]]; then
    cp "$td" "$APPDIR/usr/share/tesseract-ocr/5/tessdata/"
    break
  fi
done

# Exclusion regex for base OS / GPU / display libs that MUST come from the host
EXCLUDE_RE='^(libc\.so|libm\.so|libpthread\.so|libdl\.so|librt\.so|libresolv\.so|libutil\.so|libgcc_s\.so|libstdc\+\+\.so|ld-linux|libmvec\.so|libnsl\.so|libnss_|libanl\.so|libcrypt\.so|libz\.so|libdrm\.so|libGL\.so|libGLX\.so|libEGL\.so|libGLESv2\.so|libGLdispatch\.so|libvulkan\.so|libgbm\.so|libX11\.so|libX11-xcb\.so|libxcb|libwayland-|libexpat\.so|libfontconfig\.so|libfreetype\.so|libharfbuzz\.so|libgmp\.so|libgpg-error\.so|libzstd\.so)'

copy_deps() {
  local target="$1"
  ldd "$target" 2>/dev/null | awk '/=> \// {print $3}' | while read -r lib; do
    local base
    base="$(basename "$lib")"
    if [[ "$base" =~ $EXCLUDE_RE ]]; then
      continue
    fi
    if [[ ! -f "$APPDIR/usr/lib/$base" ]]; then
      cp -L "$lib" "$APPDIR/usr/lib/$base"
      chmod 755 "$APPDIR/usr/lib/$base"
    fi
  done
}

echo "==> Bundling non-base shared libraries..."
copy_deps "$APPDIR/usr/bin/folvo-qt"
copy_deps "$APPDIR/usr/bin/folvo"

# Also pick up runtime dependencies of bundled Qt plugins & QML modules (one pass)
find "$APPDIR/usr/plugins" "$APPDIR/usr/qml" -name '*.so*' -type f | while read -r so; do
  copy_deps "$so"
done

# Patch RPATH so binaries load bundled libs first
if command -v patchelf >/dev/null 2>&1; then
  patchelf --set-rpath '$ORIGIN/../lib' "$APPDIR/usr/bin/folvo-qt" || true
  patchelf --set-rpath '$ORIGIN/../lib' "$APPDIR/usr/bin/folvo" || true
fi

# Real Folvo PNG app icons (also fixes appimagetool .DirIcon validation)
cp "$ROOT/assets/folvo-icon-256.png" "$APPDIR/folvo.png"
ln -sf folvo.png "$APPDIR/.DirIcon"
mkdir -p "$APPDIR/usr/share/icons/hicolor/48x48/apps" \
         "$APPDIR/usr/share/icons/hicolor/64x64/apps" \
         "$APPDIR/usr/share/icons/hicolor/128x128/apps" \
         "$APPDIR/usr/share/icons/hicolor/256x256/apps" \
         "$APPDIR/usr/share/icons/hicolor/512x512/apps"
cp "$ROOT/assets/folvo-icon-48.png"  "$APPDIR/usr/share/icons/hicolor/48x48/apps/folvo.png"
cp "$ROOT/assets/folvo-icon-64.png"  "$APPDIR/usr/share/icons/hicolor/64x64/apps/folvo.png"
cp "$ROOT/assets/folvo-icon-128.png" "$APPDIR/usr/share/icons/hicolor/128x128/apps/folvo.png"
cp "$ROOT/assets/folvo-icon-256.png" "$APPDIR/usr/share/icons/hicolor/256x256/apps/folvo.png"
cp "$ROOT/assets/folvo-icon.png"     "$APPDIR/usr/share/icons/hicolor/512x512/apps/folvo.png"

# Desktop entry
cat > "$APPDIR/folvo.desktop" <<'DESK'
[Desktop Entry]
Name=Folvo
Comment=Fast, clean, minimal PDF reader powered by Folvo Core
Exec=folvo-qt %f
Icon=folvo
Terminal=false
Type=Application
MimeType=application/pdf;
Categories=Office;Viewer;
DESK
cp "$APPDIR/folvo.desktop" "$APPDIR/usr/share/applications/folvo.desktop"

# AppRun entrypoint (supports `--cli ...` to invoke folvo CLI directly)
cat > "$APPDIR/AppRun" <<'RUN'
#!/usr/bin/env bash
HERE="$(dirname "$(readlink -f "$0")")"
export LD_LIBRARY_PATH="$HERE/usr/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
export QT_PLUGIN_PATH="$HERE/usr/plugins${QT_PLUGIN_PATH:+:$QT_PLUGIN_PATH}"
export QML2_IMPORT_PATH="$HERE/usr/qml${QML2_IMPORT_PATH:+:$QML2_IMPORT_PATH}"
if [[ -z "${TESSDATA_PREFIX:-}" && -d "$HERE/usr/share/tesseract-ocr/5/tessdata" ]]; then
  export TESSDATA_PREFIX="$HERE/usr/share/tesseract-ocr/5/tessdata"
fi
if [[ "${1:-}" == "--cli" ]]; then
  shift
  exec "$HERE/usr/bin/folvo" "$@"
fi
exec "$HERE/usr/bin/folvo-qt" "$@"
RUN
chmod +x "$APPDIR/AppRun"

echo "==> Building $OUT..."
ARCH=x86_64 APPIMAGE_EXTRACT_AND_RUN=1 "$APPIMAGETOOL" "$APPDIR" "$OUT"
chmod +x "$OUT"
echo "==> Done! $(ls -lh "$OUT")"

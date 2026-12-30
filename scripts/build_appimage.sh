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

echo "==> Building Folvo (Release)..."
make -C "$ROOT" all

echo "==> Preparing AppDir at $APPDIR..."
rm -rf "$APPDIR"
mkdir -p "$APPDIR/usr/bin" "$APPDIR/usr/lib" "$APPDIR/usr/share/applications" \
         "$APPDIR/usr/share/icons/hicolor/scalable/apps" \
         "$APPDIR/usr/share/tesseract-ocr/5/tessdata" \
         "$APPDIR/usr/share/glib-2.0/schemas" \
         "$DIST"

cp "$ROOT/build/folvo-gui" "$APPDIR/usr/bin/folvo-gui"
cp "$ROOT/build/folvo" "$APPDIR/usr/bin/folvo"
strip --strip-unneeded "$APPDIR/usr/bin/folvo-gui" "$APPDIR/usr/bin/folvo" || true

# Copy bundled offline OCR language pack if installed
if [[ -f /usr/share/tesseract-ocr/5/tessdata/eng.traineddata ]]; then
  cp /usr/share/tesseract-ocr/5/tessdata/eng.traineddata \
     "$APPDIR/usr/share/tesseract-ocr/5/tessdata/"
fi

# Bundle GLib schemas so GTK4 dialogs work everywhere
if [[ -d /usr/share/glib-2.0/schemas ]]; then
  cp /usr/share/glib-2.0/schemas/org.gtk.gtk4.*.xml "$APPDIR/usr/share/glib-2.0/schemas/" 2>/dev/null || true
  cp /usr/share/glib-2.0/schemas/org.gtk.Settings.*.xml "$APPDIR/usr/share/glib-2.0/schemas/" 2>/dev/null || true
  if command -v glib-compile-schemas >/dev/null 2>&1; then
    glib-compile-schemas "$APPDIR/usr/share/glib-2.0/schemas/" || true
  fi
fi

# Exclusion regex for base OS / GPU / display libs that MUST come from the host
EXCLUDE_RE='^(libc\.so|libm\.so|libpthread\.so|libdl\.so|librt\.so|libresolv\.so|libutil\.so|libgcc_s\.so|libstdc\+\+\.so|ld-linux|libmvec\.so|libnsl\.so|libnss_|libanl\.so|libcrypt\.so|libz\.so|libdrm\.so|libGL\.so|libGLX\.so|libEGL\.so|libGLESv2\.so|libGLdispatch\.so|libvulkan\.so|libgbm\.so|libX11\.so|libX11-xcb\.so|libxcb|libwayland-|libexpat\.so|libfontconfig\.so|libfreetype\.so|libharfbuzz\.so|libgmp\.so|libgpg-error\.so|libzstd\.so)'

echo "==> Bundling non-base shared libraries..."
for bin in "$APPDIR/usr/bin/folvo-gui" "$APPDIR/usr/bin/folvo"; do
  ldd "$bin" | awk '/=> \// {print $3}' | while read -r lib; do
    base="$(basename "$lib")"
    if [[ "$base" =~ $EXCLUDE_RE ]]; then
      continue
    fi
    if [[ ! -f "$APPDIR/usr/lib/$base" ]]; then
      cp -L "$lib" "$APPDIR/usr/lib/$base"
      chmod 755 "$APPDIR/usr/lib/$base"
    fi
  done
done

# Patch RPATH so binaries load bundled libs first
if command -v patchelf >/dev/null 2>&1; then
  patchelf --set-rpath '$ORIGIN/../lib' "$APPDIR/usr/bin/folvo-gui" || true
  patchelf --set-rpath '$ORIGIN/../lib' "$APPDIR/usr/bin/folvo" || true
  for so in "$APPDIR/usr/lib/"*.so*; do
    [[ -f "$so" ]] && patchelf --set-rpath '$ORIGIN' "$so" 2>/dev/null || true
  done
fi

# Clean vector icon
cat > "$APPDIR/folvo.svg" <<'SVG'
<svg xmlns="http://www.w3.org/2000/svg" width="256" height="256" viewBox="0 0 256 256">
  <rect width="256" height="256" rx="52" fill="#172033"/>
  <rect x="54" y="38" width="148" height="180" rx="18" fill="#ffffff"/>
  <path d="M150 38l52 52h-36a16 16 0 0 1-16-16V38z" fill="#cbd5e1"/>
  <rect x="78" y="106" width="84" height="16" rx="8" fill="#3b82f6"/>
  <rect x="78" y="136" width="100" height="12" rx="6" fill="#94a3b8"/>
  <rect x="78" y="160" width="90" height="12" rx="6" fill="#94a3b8"/>
  <rect x="78" y="184" width="64" height="12" rx="6" fill="#22c55e"/>
</svg>
SVG
cp "$APPDIR/folvo.svg" "$APPDIR/usr/share/icons/hicolor/scalable/apps/folvo.svg"

# Desktop entry
cat > "$APPDIR/folvo.desktop" <<'DESK'
[Desktop Entry]
Name=Folvo
Comment=Fast, clean, minimal PDF reader powered by Folvo Core
Exec=folvo-gui %f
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
if [[ -z "${TESSDATA_PREFIX:-}" && -d "$HERE/usr/share/tesseract-ocr/5/tessdata" ]]; then
  export TESSDATA_PREFIX="$HERE/usr/share/tesseract-ocr/5/tessdata"
fi
if [[ -d "$HERE/usr/share/glib-2.0/schemas" ]]; then
  export GSETTINGS_SCHEMA_DIR="$HERE/usr/share/glib-2.0/schemas${GSETTINGS_SCHEMA_DIR:+:$GSETTINGS_SCHEMA_DIR}"
fi
if [[ "${1:-}" == "--cli" ]]; then
  shift
  exec "$HERE/usr/bin/folvo" "$@"
fi
exec "$HERE/usr/bin/folvo-gui" "$@"
RUN
chmod +x "$APPDIR/AppRun"

echo "==> Building $OUT..."
ARCH=x86_64 APPIMAGE_EXTRACT_AND_RUN=1 "$APPIMAGETOOL" "$APPDIR" "$OUT"
chmod +x "$OUT"
echo "==> Done! $(ls -lh "$OUT")"

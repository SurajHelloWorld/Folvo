<p align="center">
  <img src="assets/folvo-banner.png" alt="Folvo" width="520" />
</p>

<p align="center">
  A fast, clean, minimal PDF reader for Linux powered by <strong>Folvo Core</strong> (<code>libfolvo</code>).
</p>

| Component | Name |
|---|---|
| Application | **Folvo** (`folvo-qt` primary Qt 6 Quick GPU frontend; `folvo-gui` legacy GTK4 fallback) |
| Rendering engine | **Folvo Core** |
| Library | **`libfolvo`** (`libfolvo.a`) |
| CLI | **`folvo`** |
| Repository | **[Folvo](https://github.com/SurajHelloWorld/Folvo)** |

## Highlights

- **Ultra-fast rendering (`Folvo Core` / `libfolvo`)**: UI-agnostic C11 engine built directly on MuPDF for huge (1,000+ page) and vector/image-heavy PDFs.
- **Parallel tiled rendering**: Cloned `fz_context` worker threads rasterize `512×512` tiles in parallel from cached immutable `fz_display_list` objects.
- **Progressive rendering & bounded caches**: Low-res previews appear immediately; byte-budgeted LRU tile cache (256 MiB default), display-list cache, and stext cache keep memory strictly bounded.
- **Virtual viewport scrolling**: Viewport-sized canvas backed by standalone scroll adjustments — handles 1,000+ page PDFs without hitting Cairo/GL surface-height limits.
- **Text extraction & copy everywhere**:
  - Accurate text selection and clipboard copy on standard PDFs.
  - Ignores advisory copy-disable permission flags on unencrypted/owner-only PDFs (plus CLI/UI option to save an unlocked copy).
  - Lazy offline **Tesseract OCR** fallback for scanned, image-only, or broken-encoding PDFs (full page or dragged region box).
- **Real PDF annotations + Undo/Redo**: Highlight, Underline, Strikeout, Sticky Note, FreeText, Freehand Ink, plus incremental save (`Ctrl+S`) for O(delta) saving.
- **Basic PDF editing**: Rotate, delete, reorder, duplicate pages, insert blank page, merge/append PDF, split/extract range, edit metadata, redact & replace text region, flatten annotations.
- **Fast search**: Streaming async search (cancellable) + optional lazy trigram inverted index for sub-millisecond repeat searches.
- **Neat minimal UI**: Collapsible Outline/Annotations sidebar, dark/invert reading mode (`i`), link jump-back history (`[`), XDG reading-position resume, and live performance HUD (`F12`).

## Dependencies (Ubuntu / Debian)

```bash
sudo apt-get install build-essential cmake pkg-config \
  libmupdf-dev mupdf-tools libgtk-4-dev libtesseract-dev tesseract-ocr-eng \
  libharfbuzz-dev libjbig2dec0-dev libmujs-dev libgumbo-dev \
  libopenjp2-7-dev libjpeg-dev zlib1g-dev libleptonica-dev
```

## Build & Test

```bash
make          # builds libfolvo.a, folvo CLI, folvo-gui, and test_core
make test     # generates fixture PDFs and runs all 55 core checks
make bench    # runs performance benchmark on 1,000-page PDF
```

## Usage

```bash
# Launch Folvo desktop viewer
./build/folvo-gui path/to/document.pdf
./build/folvo-gui --perf --cache-mb 512 path/to/document.pdf

# folvo CLI (no GTK dependency)
./build/folvo info doc.pdf --outline
./build/folvo text doc.pdf --page 1
./build/folvo ocr doc.pdf --page 1
./build/folvo search doc.pdf "query" --index
./build/folvo edit doc.pdf --unlock --rotate 1 90 -o unlocked.pdf
./build/folvo edit doc.pdf --merge other.pdf -o merged.pdf
./build/folvo edit doc.pdf --extract 1-10 -o part.pdf
./build/folvo bench doc.pdf
```

## Core Benchmark (1,000-page PDF, 3 workers)

| Metric | Result |
|---|---|
| Cold open (1,000 pages) | **10.4 ms** (RSS 9.5 → 12.2 MiB) |
| First page render (1.5×, 918×1188 px) | **13.1 ms** |
| Zoom re-render (2.5× from display-list cache) | **22.9 ms** |
| Parallel tiled render (60 pages, 360 tiles) | **184.4 ms** (3.07 ms/page, **1,952 tiles/s**) |
| Tile cache hit latency | **0.001 ms/tile** (1 µs) |
| Search (raw → trigram-indexed, 1,000 pages) | 977.9 ms → **0.95 ms** (>1,000× faster) |

See [ARCHITECTURE.md](ARCHITECTURE.md) for collected requirements, engine comparison, and performance design details.

## Qt 6 Quick / QML GPU Frontend (`folvo-qt`)

`folvo-qt` adds a native GPU-accelerated Qt 6 Quick Scene Graph viewport (`QQuickItem` + `QSGTransformNode` + `QSGSimpleTextureNode`) on top of the unchanged headless C11 `libfolvo` core:

- **GPU-resident LRU tile texture pool**: Tiles are uploaded once as opaque `RGBA8888` `QSGTexture`s and kept resident within a configurable budget (`--gpu-budget-mb <N>` or `FOLVO_GPU_BUDGET_MB`, default `256` MiB).
- **Transform-only zoom & pan**: Zooming and panning update `QSGTransformNode` matrices with `0.00 MB` texture uploads during interaction.
- **Strictly non-overlapping composition**: Missing exact-resolution tiles fall back to cropped sub-rects from the single best GPU-resident scale (or page preview), maintaining `1.000×` overdraw.
- **Exact final sharpness**: `QSGTexture::Linear` during scaled reprojection, `QSGTexture::Nearest` at exact 1:1 target scale once zoom settles.
- **Integrated GPU & software fallback**: `--rhi vulkan|opengl|software|auto` (or `FOLVO_RHI_BACKEND`).

### Primary Packaging: Fedora (RPM) & AppImage

Folvo currently focuses on **RPM (Fedora)** and **AppImage** first (other formats like Arch/Debian will follow later):

```bash
# Build Fedora RPM locally (on Fedora)
sudo dnf install rpm-build cmake ninja-build gcc gcc-c++ pkgconf-pkg-config git \
  qt6-qtbase-devel qt6-qtdeclarative-devel mupdf-devel tesseract-devel \
  tesseract-langpack-eng harfbuzz-devel openjpeg2-devel jbig2dec-devel \
  libjpeg-turbo-devel gumbo-parser-devel mujs-devel zlib-devel
./scripts/build_rpm.sh
sudo dnf install ./dist/folvo-*.x86_64.rpm

# Build Qt 6 AppImage locally
./scripts/build_appimage.sh
./dist/Folvo-x86_64.AppImage path/to/document.pdf
```

Prebuilt **RPM** and **AppImage** artifacts are published automatically on push to `main` via GitHub Actions (`.github/workflows/release-appimage.yml`).

### Build & Run from Source (CMake + Ninja)

```bash
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DFOLVO_BUILD_QT=ON
cmake --build build -j"$(nproc)"
./build/folvo-qt --rhi auto --gpu-budget-mb 256 path/to/document.pdf
./build/folvo-qt --bench --rhi vulkan path/to/document.pdf
```

### RHI Benchmark Summary (Software Drivers in Headless VM)

> Tested on Ubuntu 24.04 VM (4 vCPU, 15 GiB RAM, `xvfb-run`). OpenGL used Mesa `llvmpipe`, Vulkan used Mesa `lavapipe`, and Software used Qt Quick's 2D software renderer. No hardware GPU performance counters exist in this VM. Only one land-use map (`4.PROPOSED_LANDUSE_MAP.pdf`) was present on disk; `plan-10000.pdf` was used as the second heavy PDF.

| PDF | Backend | GPU Used (MB) | Overdraw | Zoom Upload | Frame Median / p95 (ms) | Zoom Settle→Sharp (ms) | RSS (MB) |
|---|---|---:|---:|---:|---:|---:|---:|
| `4.PROPOSED_LANDUSE_MAP.pdf` | OpenGL | 23.54 | 1.000× | 0.00 MB | 15.80 / 23.15 | 1699.1 | 230.5 |
| `4.PROPOSED_LANDUSE_MAP.pdf` | Vulkan | 23.54 | 1.000× | 0.00 MB | 19.36 / 34.67 | 976.1 | 240.2 |
| `4.PROPOSED_LANDUSE_MAP.pdf` | Software | 23.54 | 1.000× | 0.00 MB | 15.82 / 18.32 | 1680.1 | 133.0 |
| `plan-10000.pdf` | OpenGL | 18.00 | 1.000× | 0.00 MB | 15.35 / 40.61 | 16.7 | 207.3 |
| `plan-10000.pdf` | Vulkan | 18.00 | 1.000× | 0.00 MB | 24.23 / 59.02 | 18.8 | 226.8 |
| `plan-10000.pdf` | Software | 22.00 | 1.000× | 0.00 MB | 13.44 / 18.69 | 48.2 | 118.5 |


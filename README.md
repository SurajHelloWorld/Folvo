# Folvo

A fast, clean, minimal, neat PDF reader for Linux powered by **Folvo Core** (`libfolvo`).

| Component | Name |
|---|---|
| Application | **Folvo** (`folvo-gui`) |
| Rendering engine | **Folvo Core** |
| Library | **`libfolvo`** (`libfolvo.a`) |
| CLI | **`folvo`** |
| Repository | **`folvo`** |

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

# Folvo — Requirements, Research & Architecture

| Component | Name |
|---|---|
| Application | **Folvo** (`folvo-gui`) |
| Rendering engine | **Folvo Core** |
| Library | **`libfolvo`** (`libfolvo.a`) |
| CLI | **`folvo`** |
| Repository | **`folvo`** |

## 1. Collected Project Requirements

- **Primary Goal**: Ultra-fast, clean, minimal, neat PDF reader for Linux with **performance as #1 priority**, including on very large (1,000+ page) and very heavy (vector/image-dense) PDFs.
- **Scope**: Minimal, *not too minimal* — rock-solid core viewer, basic PDF features, text selection & copying, basic annotations, and basic PDF editing.
- **Text Copying & Uncopyable PDFs**:
  - Reliable text selection and clipboard copy on standard PDFs.
  - Copy text from **permission-restricted PDFs** (advisory `P` copy-disable flag when document opens without a user password).
  - Copy text from **scanned / image-only / broken-cmap PDFs** via lazy on-demand **OCR** (both region-drag OCR and full-page OCR).
- **Annotations**: Real PDF-spec annotations stored in the file (Highlight, Underline, Strikeout, Sticky Note, FreeText, Freehand Ink), delete, edit comment, undo/redo.
- **Basic PDF Editing**: Rotate/delete/reorder/duplicate pages, insert blank page, merge/append PDF, split/extract page range, metadata editing, strip copy/print restrictions, region redact/replace text, flatten annotations.
- **Save Performance**: Incremental save (O(delta), fast even on huge PDFs) + full optimized rewrite (garbage collection + deflate compression).
- **Architecture Priority**: Build a powerful, clean, UI-agnostic **Folvo Core** engine (`libfolvo`) first, paired with a neat minimal native Linux frontend so visual polish and UX can iterate freely later.

---

## 2. Engine & Technology Research

### PDF Engine Comparison (Linux, Performance Focus)

| Engine | Language | Render Speed | Memory Footprint | Editing & Annotations | Licensing | Notes |
|---|---|---|---|---|---|---|
| **MuPDF (chosen for Folvo Core)** | C | **Top tier** (1.5–3× faster than Poppler) | **Lowest** (~20–50 MB) | **Full native API** (create/edit annotations, incremental save, redaction, graft/merge/split, display lists) | AGPLv3 / commercial | Small C API, thread-safe `fz_display_list`, built-in `fz_try`/`fz_catch`, widely packaged (`libmupdf-dev`). Powers SumatraPDF & Sioyek. |
| PDFium | C++ | Top tier (neck-and-neck with MuPDF) | Low–medium | Viewing strong; structural editing & incremental save more awkward | BSD-3 | Heavy build / ~15–20 MB shared lib; not packaged as standard Debian/Ubuntu `-dev`. |
| Poppler (+Cairo) | C++ | Slower (Cairo vector overhead) | Higher | Limited annotation editing, slower text extraction | GPLv2+ | Default in Evince/Zathura-poppler; Cairo bottleneck on complex vector PDFs. |
| Pure Rust (`lopdf`, etc.) | Rust | No mature full-spec rasterizer yet | Very low | Good for raw object manipulation | MIT | Cannot replace MuPDF/PDFium for complex/malformed PDF rendering. |

### Key Performance Techniques

1. **Separated Display-List Parsing & Parallel Tile Rasterization**
   - MuPDF forbids concurrent use of the same `fz_document`/`fz_page`, *but* allows concurrent execution of an immutable `fz_display_list` across multiple threads with cloned `fz_context` instances.
   - One mutex-guarded document owner creates `fz_display_list` objects; a pool of worker threads (`clamp(nproc - 1, 1, 8)`) rasterizes `512×512` tiles in parallel.
2. **Progressive Rendering & Virtual Viewport**
   - Low-resolution page preview renders first for immediate feedback during fast scrolling or zooming.
   - High-resolution `512×512` tiles refine smoothly over the preview.
   - Viewport-sized canvas backed by standalone `GtkAdjustment` scrollbars avoids Cairo/GL 32k surface-height overflows on 1,000+ page documents.
3. **Generation-Stamped Priority Queue**
   - Tile jobs are prioritized: `visible high-res` > `visible low-res preview` > `adjacent prefetch`.
   - Rapid scrolling/zooming increments a monotonic `view_gen`; obsolete queued jobs are dropped before executing.
4. **Strict Byte-Budgeted Caches**
   - **Tile Cache**: LRU bounded by RAM budget (default **256 MiB**, configurable).
   - **Display-List Cache**: LRU (default **64 pages**) — zooming & panning re-rasterize from compact vector lists without re-parsing PDF streams.
   - **Text Cache (`fz_stext_page`)**: LRU (default **48 pages**) for instant selection & copy.
   - **MuPDF Store**: Bounded internal decoded-object store (default **128 MiB**).
5. **Fast Cold Open on Massive PDFs**
   - Document open reads trailer/xref/page count/outline lazily without parsing page content streams.
   - Page dimensions use fast bounds probing with lazy population for large (>150-page) documents.
6. **Sub-Millisecond Repeat Search (Streaming + Trigram Index)**
   - Keystroke search streams matches asynchronously from current page (cancellable instantly).
   - Optional trigram inverted index narrows searches on 1,000+ page documents to candidate pages only.
7. **Zero-Cost Optional OCR**
   - Tesseract is initialized lazily only when the user invokes OCR on a page or dragged region, operating directly on in-memory RGBA tile buffers with zero temp files.
8. **Native Incremental Save & Instant Dark Mode**
   - `Ctrl+S` appends only modified PDF objects via `pdf_save_document(..., do_incremental=1)`.
   - Smart dark-mode reading applies a 256-entry luminance-preserving inversion LUT at display time (zero PDF re-render).

---

## 3. Repository Layout

```text
folvo/
├── CMakeLists.txt
├── Makefile                  # build, test, bench shortcuts
├── folvo.desktop             # Linux desktop entry ("Folvo")
├── README.md
├── ARCHITECTURE.md
├── src/
│   ├── core/                 # libfolvo — Folvo Core engine (UI-agnostic C11)
│   │   ├── folvo.h           # Public C API
│   │   ├── folvo_internal.h  # Internal structs & helpers
│   │   ├── fv_locks.c        # pthread fz_locks_context + utilities
│   │   ├── fv_cache.c        # Byte-budget LRU caches (tiles, display lists, stext)
│   │   ├── fv_doc.c          # Open/close, auth, permissions, metadata, outline, links
│   │   ├── fv_render.c       # Parallel tiled renderer, priority queue, invert LUT
│   │   ├── fv_text.c         # Extraction, selection quads, trigram index, async search
│   │   ├── fv_ocr.c          # Lazy Tesseract OCR (full page & region crop)
│   │   ├── fv_annot.c        # PDF annotations CRUD + undo/redo stack
│   │   ├── fv_edit.c         # Page ops, merge/split, metadata, redact, flatten, save
│   │   └── fv_state.c        # XDG reading-position persistence
│   ├── cli/
│   │   └── main.c            # folvo CLI: info, text, ocr, search, edit, bench
│   └── ui/
│       └── main.c            # folvo-gui: minimal, neat GTK4 reader
└── tests/
    ├── test_core.c           # Core unit & integration tests (55 checks)
    └── gen_test_pdfs.py      # Stress-test PDF generator (1000p, copy-locked, scanned OCR)
```

---

## 4. Security & Privacy Notes on "Uncopyable" PDFs

- **Permission-bit PDFs** (owner password / restricted `P` flag, no user open password): The PDF is readable without decryption credentials. Folvo extracts text directly and provides an explicit **Save Unlocked Copy** option to write an unrestricted copy.
- **Scanned / image-only / broken-font PDFs**: No usable embedded text exists; Folvo runs local offline Tesseract OCR on the selected region or page.
- **User-password encrypted PDFs**: Genuinely encrypted content; Folvo prompts for the open password cleanly rather than attempting password cracking.

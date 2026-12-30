# Folvo Core — Engineering Decision Record & Benchmark Handoff

## 1. Environment & Pinned Dependencies

- **OS / Arch**: Linux x86_64 (Ubuntu 24.04 container, 4 logical CPUs, 15 GiB RAM)
- **Compiler**: GCC 13.3.0 (`-O2 -std=c11 -Wall -Wextra -Wno-unused-parameter`)
- **Build System**: CMake 3.28.3 (Ninja 1.11.1 also available)
- **PDF Engine**: MuPDF **1.23.10** (`libmupdf-dev 1.23.10+ds1-1build3`, static `libmupdf.a`)
  - **Licensing note**: MuPDF is **AGPLv3** or Artifex commercial license. Keep backend types strictly private behind [`src/core/folvo.h`](src/core/folvo.h).
- **OCR**: Tesseract **5.3.4** (`libtesseract-dev`, lazy-loaded only on OCR calls)
- **Optional GUI**: GTK4 **4.14.5** (`folvo-gui`, separate from headless `libfolvo.a` and `folvo` CLI)

---

## 2. Baseline Reproduction — Stale Layer Display-List Bug

Running the companion kit's `layers/probe.c` against MuPDF 1.23.10 on `plan-10000.pdf` (10,000 flat pages, 500 OCG layers, opening human sheet 9,000 at 1920×1080):

| Metric | Trial 1 | Trial 2 | Trial 3 | Median |
|---|---:|---:|---:|---:|
| File open | 3.00 ms | 2.45 ms | 3.23 ms | **3.00 ms** |
| First page lookup/load (sheet 9,000) | 91.41 ms | 79.83 ms | 82.24 ms | **82.24 ms** |
| Initial display-list record | 77.07 ms | 67.53 ms | 67.07 ms | **67.53 ms** |
| First total | 276.37 ms | 251.61 ms | 266.11 ms | **266.11 ms** |
| Warm full-viewport replay | 108.65 ms | 121.38 ms | 102.42 ms | **108.65 ms** |
| Warm 64×1080 exposed-edge strip | 5.53 ms | 7.11 ms | 5.54 ms | **5.54 ms** |
| Toggle `Layer 127` | 0.001 ms | 0.001 ms | 0.001 ms | **0.001 ms** |
| Rebuild display list | 45.32 ms | 70.92 ms | 45.85 ms | **45.85 ms** |
| Toggle → correct pixels | 145.95 ms | 164.98 ms | 143.61 ms | **145.95 ms** |
| Changed pixels | **2,584** | **2,584** | **2,584** | **2,584** |
| **Stale pixels when replaying old list** | **2,584** | **2,584** | **2,584** | **2,584 (100% wrong)** |
| Jump to sheet 17 load / total | 0.01 / 188.34 ms | 0.01 / 154.84 ms | 0.01 / 158.04 ms | **0.01 / 158.04 ms** |

**Root cause verified**: Replaying a pre-toggle `fz_display_list` produces **2,584 stale pixels** (100% of the changed area) after hiding `Layer 127`.

---

## 3. Changes Implemented in Folvo Core (`libfolvo`)

1. **OCG Layer Engine ([`src/core/fv_layers.c`](src/core/fv_layers.c))**
   - Enumeration, lookup by name, individual & batched visibility changes, named layer configuration selection, UI entry listing & toggle (checkbox/radio/locked), and explicit persist-default.
   - Tracks monotonic `layer_rev` and deterministic 64-bit FNV-1a `layer_cfg_hash` of effective visibility state.
   - Toggles are **O(layer count)** microseconds — never iterate, reopen, or rasterize 10,000 pages.
2. **Layer-Safe Tile & Display-List Caches ([`src/core/fv_cache.c`](src/core/fv_cache.c), [`src/core/fv_render.c`](src/core/fv_render.c))**
   - `fv_tile_key` and `fv_dlist_entry` both carry `layer_cfg_hash` and `page_rev`.
   - Workers verify `(page_rev, layer_cfg_hash)` before building a list **and** again before publishing output.
   - Multi-config display-list cache allows `A → B → A` restores to reuse `A`'s display list with zero rebuild.
   - `fv_dlist_cache_invalidate_page` now removes **all** cached layer configs for an edited page.
3. **Headless Async Viewport Session & `MERGE_DUE` Scheduler ([`src/core/fv_session.c`](src/core/fv_session.c))**
   - Non-blocking `fv_session_submit_view`, `fv_session_acquire_snapshot`, `fv_session_release_snapshot`, and `fv_session_request_layer[_batch]`.
   - Drains ordered layer mutations before rendering pending views so rapid bursts only build the **final** effective display list.
   - `FV_SCHED_MERGE_DUE` coalesces adjacent/overlapping already-due strips with zero wait (switchable against `FV_SCHED_FIFO`).
   - Exact generation, `page_rev`, `layer_rev`, and `layer_cfg_hash` stamped on every published snapshot.
4. **Tier Presets & Revision-Aware Highlight Editing ([`src/core/fv_doc.c`](src/core/fv_doc.c), [`src/core/fv_annot.c`](src/core/fv_annot.c))**
   - `fv_config_for_tier(FV_TIER_MINIMUM | FV_TIER_EVERYDAY | FV_TIER_DESKTOP)` with 32 / 64 / 128 MiB MuPDF store targets.
   - `cfg.skip_initial_probe` eliminates eager page probing when opening directly at a distant sheet (e.g., sheet 9,000).
   - Added `fv_annot_set_color`, `fv_annot_set_opacity`, `fv_annot_move_quads`, `fv_annot_move_rect` with full incremental save and reopen verification.

---

## 4. Measured Results (Release Build)

### Layer Correctness, Rapid Toggles & Highlight Edit (`./build/bench_layers`)

| Test Case | Open | Direct | List | 64×1080 Strip | Toggle → Exact | Changed / Stale Px | A→B→A Restore | Jump p.17 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| `plan-1` (sheet 1, n=5) | 21.45 ms | 166.3 ms | 158.3 ms | **7.83 ms** | 162.9 ms | 2,584 / **0** | **104.3 ms** | — |
| `plan-10000` (sheet 9,000, n=5) | 25.86 ms | 253.2 ms | 160.5 ms | **7.89 ms** | 166.2 ms | 2,584 / **0** | **104.8 ms** | 167.8 ms |

- **20× rapid layer toggles**: `max_ack = 0.001 ms`, `layer_applied = 20`, `dropped_stale = 19`, **`dlist_rebuilds = 1`**, `total_settle = 257.3 ms`, final snapshot **0 pixel diff** vs fresh direct render.
- **Highlight create / recolor / opacity / move / incremental save / reopen**: save in **0.37 ms**, **0 pixel diff** vs direct render.
- **All 11,053 checks passed** (`bench_layers`) and **all 55 checks passed** (`test_core`).

### Deterministic Pan Controls (`./build/bench_pan`, `plan-1.pdf` at 2×)

| Viewport / Cadence | Policy | Jobs | Merged | Settle Median | Missing Area-Time | CPU |
|---|---|---:|---:|---:|---:|---:|
| 1920×1080, 16×64px @ 5.56 ms (180 Hz) | `FIFO` | 16 | 0 | 17.02 ms | 23.35 ms | 97.58 ms |
| 1920×1080, 16×64px @ 5.56 ms (180 Hz) | **`MERGE_DUE`** | **15** | **1** | **11.12 ms (-34.7%)** | **22.77 ms** | **92.48 ms** |
| 1366×768, 8×64px @ 16.67 ms (60 Hz) | `FIFO` | 8 | 0 | 6.42 ms | 22.18 ms | 47.84 ms |
| 1366×768, 8×64px @ 16.67 ms (60 Hz) | `MERGE_DUE` | 8 | 0 | 7.57 ms | 22.24 ms | 51.86 ms |

*(Honest note: at 60 Hz with 16.67 ms budget, each 64×768 strip finishes in ~6 ms so no queue backlog forms to merge; `MERGE_DUE` wins clearly under 180 Hz backlog.)*

---

## 5. Untested / Blocked Scope (Explicit)

- **Physical laptop / Ryzen 5 7600 / RX 6600 / battery & thermal runs**: Untested (container VM only).
- **Viewer-vs-viewer** comparisons (Okular, GNOME Papers, Evince, Zathura, Chromium): Not installed in this headless container.
- **PDFium / Poppler** side-by-side in this container: Not linked in this build (companion kit evidence retained separately).
- **10-minute endurance, malformed PDF fuzz corpus, Hindi/RTL/CJK/Type 3 fixtures**: Deferred next milestone.

---

## 6. One-Command Reproduction

```bash
make all && ./build/test_core && ./build/bench_layers && ./build/bench_pan
```

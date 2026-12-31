#!/usr/bin/env bash
set -euo pipefail

# Folvo General-Purpose PDF Benchmark Corpus
# Generates deterministic synthetic PDFs covering diverse real-world categories
# and optionally benchmarks any extra PDF paths passed as arguments.

BIN="${FOLVO_BIN:-./build/folvo-qt}"
RHI="${FOLVO_RHI:-opengl}"
OUT_DIR="${CORPUS_DIR:-/tmp/folvo_corpus}"
mkdir -p "$OUT_DIR"

python3 - "$OUT_DIR" <<'PY'
import os, sys, zlib

out = sys.argv[1]

def write_pdf(path, objs):
    with open(path, "wb") as f:
        f.write(b"%PDF-1.4\n%\xe2\xe3\xcf\xd3\n")
        offsets = [0]
        for i, data in enumerate(objs, 1):
            offsets.append(f.tell())
            if isinstance(data, str): data = data.encode("latin1")
            f.write(f"{i} 0 obj\n".encode("latin1") + data + b"\nendobj\n")
        xref = f.tell()
        f.write(f"xref\n0 {len(objs)+1}\n0000000000 65535 f \n".encode("latin1"))
        for off in offsets[1:]:
            f.write(f"{off:010d} 00000 n \n".encode("latin1"))
        cat_id = len(objs)
        f.write(f"trailer\n<< /Size {len(objs)+1} /Root {cat_id} 0 R >>\nstartxref\n{xref}\n%%EOF\n".encode("latin1"))

def make_simple_pdf(path, pages_spec):
    objs = [b""]
    font_id = len(objs) + 1
    objs.append(b"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>")
    pids = []
    for w, h, rot, content, extra_res in pages_spec:
        cbytes = content.encode("latin1")
        cid = len(objs) + 1
        objs.append(b"<< /Length %d >>\nstream\n%s\nendstream" % (len(cbytes), cbytes))
        res = f"<< /Font << /F1 {font_id} 0 R >> {extra_res} >>"
        pid = len(objs) + 1
        objs.append(f"<< /Type /Page /Parent 1 0 R /MediaBox [0 0 {w} {h}] /Rotate {rot} /Resources {res} /Contents {cid} 0 R >>".encode("latin1"))
        pids.append(pid)
    objs[0] = f"<< /Type /Pages /Kids [{' '.join(f'{p} 0 R' for p in pids)}] /Count {len(pids)} >>".encode("latin1")
    objs.append(b"<< /Type /Catalog /Pages 1 0 R >>")
    write_pdf(path, objs)

# 1. Text PDF (10p)
make_simple_pdf(os.path.join(out, "01_text.pdf"), [
    (612, 792, 0, "BT /F1 12 Tf 50 740 Td (Folvo Text Corpus Page %d) Tj 0 -20 Td /F1 9 Tf " % (p+1) +
     " ".join(f"(Line {r+1}: Fast minimal PDF rendering benchmark.) Tj 0 -14 Td" for r in range(44)) + " ET", "")
    for p in range(10)
])

# 2. Book (300p)
make_simple_pdf(os.path.join(out, "02_book_300p.pdf"), [
    (612, 792, 0, f"BT /F1 11 Tf 60 735 Td (Chapter {p//30+1} - Page {p+1}) Tj 0 -18 Td /F1 9 Tf " +
     " ".join(f"(Paragraph {r+1}: Multipage book layout.) Tj 0 -16 Td" for r in range(30)) + " ET", "")
    for p in range(300)
])

# 3. Transparency / Blending
gs_objs = [b""]
gs_objs.append(b"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>")
gs_objs.append(b"<< /Type /ExtGState /ca 0.45 /CA 0.70 /BM /Multiply >>")
c_alpha = (
    "0.95 0.95 0.98 rg 0 0 612 792 re f "
    "/GS1 gs 0.9 0.1 0.1 rg 80 350 280 280 re f "
    "0.1 0.4 0.9 rg 220 260 280 280 re f "
    "0.1 0.8 0.3 rg 150 180 280 280 re f "
    "BT /F1 16 Tf 0 0 0 rg 50 740 Td (Transparency & Multiply Blend Test) Tj ET"
).encode("latin1")
gs_objs.append(b"<< /Length %d >>\nstream\n%s\nendstream" % (len(c_alpha), c_alpha))
gs_objs.append(b"<< /Type /Page /Parent 1 0 R /MediaBox [0 0 612 792] /Resources << /Font << /F1 2 0 R >> /ExtGState << /GS1 3 0 R >> >> /Contents 4 0 R >>")
gs_objs[0] = b"<< /Type /Pages /Kids [5 0 R] /Count 1 >>"
gs_objs.append(b"<< /Type /Catalog /Pages 1 0 R >>")
write_pdf(os.path.join(out, "03_transparency.pdf"), gs_objs)

# 4. Mixed dimensions & rotations (0, 90, 180, 270)
make_simple_pdf(os.path.join(out, "04_mixed_rot.pdf"), [
    (612, 792, 0, "BT /F1 16 Tf 50 700 Td (Portrait 0 deg) Tj ET 0.2 0.4 0.8 RG 2 w 20 20 572 752 re S", ""),
    (792, 612, 90, "BT /F1 16 Tf 50 500 Td (Landscape 90 deg) Tj ET 0.8 0.2 0.2 RG 2 w 20 20 752 572 re S", ""),
    (842, 1191, 180, "BT /F1 20 Tf 60 1100 Td (A3 180 deg) Tj ET 0.2 0.7 0.3 RG 3 w 30 30 782 1131 re S", ""),
    (1191, 842, 270, "BT /F1 20 Tf 60 760 Td (A3 270 deg) Tj ET 0.7 0.5 0.1 RG 3 w 30 30 1131 782 re S", ""),
])

# 5. Image-heavy / Scanned photo
def make_img_pdf(path, w_px, h_px, pages, text):
    row_base = bytearray()
    for x in range(w_px): row_base.extend([(x*3)&255, (x*5+60)&255, (x*7+120)&255])
    raw = bytearray()
    for y in range(h_px):
        sh = (y*2)&63
        raw.extend(bytes((b^sh)&255 for b in row_base))
    comp = zlib.compress(bytes(raw), level=1)
    objs = [b""]
    objs.append(b"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>")
    objs.append(f"<< /Type /XObject /Subtype /Image /Width {w_px} /Height {h_px} /ColorSpace /DeviceRGB /BitsPerComponent 8 /Filter /FlateDecode /Length {len(comp)} >>\nstream\n".encode("latin1") + comp + b"\nendstream")
    pids = []
    for p in range(pages):
        content = "q 612 0 0 792 0 0 cm /Im0 Do Q" + (f" BT /F1 18 Tf 40 740 Td 1 1 1 rg (Photo Page {p+1}) Tj ET" if text else "")
        cb = content.encode("latin1")
        cid = len(objs) + 1
        objs.append(b"<< /Length %d >>\nstream\n%s\nendstream" % (len(cb), cb))
        pid = len(objs) + 1
        objs.append(f"<< /Type /Page /Parent 1 0 R /MediaBox [0 0 612 792] /Resources << /Font << /F1 2 0 R >> /XObject << /Im0 3 0 R >> >> /Contents {cid} 0 R >>".encode("latin1"))
        pids.append(pid)
    objs[0] = f"<< /Type /Pages /Kids [{' '.join(f'{p} 0 R' for p in pids)}] /Count {len(pids)} >>".encode("latin1")
    objs.append(b"<< /Type /Catalog /Pages 1 0 R >>")
    write_pdf(path, objs)

make_img_pdf(os.path.join(out, "05_scanned_4p.pdf"), 1200, 1550, 4, False)
make_img_pdf(os.path.join(out, "06_photo_6p.pdf"), 1600, 2000, 6, True)
PY

FILES=("$OUT_DIR"/*.pdf "$@")
printf "%-22s %7s %7s %7s %6s %6s %6s %6s %7s %7s %7s\n" \
  "FILE" "FV_MS" "BASE_MS" "SETL_MS" "Z_FPS" "Z_MAX" "OVERD" "RSS_MB" "NU_CPU" "FB_LKP" "F_TRUE"

for f in "${FILES[@]}"; do
  [ -f "$f" ] || continue
  name="$(basename "$f")"
  json=$(xvfb-run -a -s "-screen 0 1280x800x24" "$BIN" --bench --rhi "$RHI" "$f" 2>/dev/null | sed -n '/^{/,/^}/p')
  echo "$json" | jq -r --arg n "$name" '
    "\($n)|\(.first_visible_ms)|\(.base_ready_ms)|\(.final_settle_ms)|\(.zoom_actual_fps)|\(.zoom_frame_ms_max)|\(.overdraw_avg)|\(.memory_breakdown.rss_mb)|\(.tile_audit.never_fetched_cached_cpu_ms)|\(.trajectory.max_fallback_lookups)|\(.resolution_quality.focal_true_regressions)"
  ' | awk -F'|' '{printf "%-22s %7s %7s %7s %6s %6s %6s %6s %7s %7s %7s\n",$1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11}'
done

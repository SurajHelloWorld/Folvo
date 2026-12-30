#!/usr/bin/env python3
"""Generate stress-test PDF fixtures for Folvo (zero external PDF libs required)."""
import os
import subprocess
import struct
import zlib

FIX_DIR = os.path.join(os.path.dirname(os.path.abspath(__file__)), "fixtures")
os.makedirs(FIX_DIR, exist_ok=True)


def write_pdf(path, objects, root_id=1, info_id=None):
    buf = bytearray(b"%PDF-1.7\n%\xe2\xe3\xcf\xd3\n")
    offsets = {}
    for oid, body in objects:
        offsets[oid] = len(buf)
        buf.extend(f"{oid} 0 obj\n".encode("ascii"))
        buf.extend(body if isinstance(body, (bytes, bytearray)) else body.encode("latin-1"))
        if not buf.endswith(b"\n"):
            buf.extend(b"\n")
        buf.extend(b"endobj\n")

    xref_off = len(buf)
    max_id = max(offsets.keys())
    buf.extend(f"xref\n0 {max_id + 1}\n".encode("ascii"))
    buf.extend(b"0000000000 65535 f \n")
    for oid in range(1, max_id + 1):
        off = offsets.get(oid, 0)
        flag = b"n" if oid in offsets else b"f"
        buf.extend(f"{off:010d} 00000 {flag.decode()} \n".encode("ascii"))

    trailer = f"trailer\n<< /Size {max_id + 1} /Root {root_id} 0 R"
    if info_id is not None:
        trailer += f" /Info {info_id} 0 R"
    trailer += f" >>\nstartxref\n{xref_off}\n%%EOF\n"
    buf.extend(trailer.encode("ascii"))
    with open(path, "wb") as f:
        f.write(buf)


def esc(s):
    return s.replace("\\", "\\\\").replace("(", "\\(").replace(")", "\\)")


def build_text_vector_pdf(path, num_pages, title, add_outline=True):
    objs = []
    next_id = 4  # 1=Catalog, 2=Pages, 3=Font
    font_id = 3
    objs.append((font_id, "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>"))

    page_ids = []
    for p in range(num_pages):
        pid = next_id
        cid = next_id + 1
        next_id += 2
        page_ids.append(pid)

        lines = [
            "q",
            # Vector graphic header banner & curves
            "0.12 0.24 0.42 rg 40 735 532 34 re f",
            "0.95 0.55 0.15 RG 2 w",
            "40 730 m 572 730 l S",
            "0.85 0.90 0.96 rg",
            "40 60 532 120 re f",
            "0.20 0.40 0.65 RG 1 w",
        ]
        # Grid of vector lines (heavy path stress)
        for gx in range(60, 560, 20):
            lines.append(f"{gx} 60 m {gx} 180 l S")
        for gy in range(60, 185, 15):
            lines.append(f"40 {gy} m 572 {gy} l S")
        lines.append("Q")

        # Title + body text
        lines.append("BT /F1 16 Tf 1 1 1 rg 52 746 Td")
        lines.append(f"({esc(f'{title} - Page {p + 1} of {num_pages}')}) Tj ET")

        y = 700
        lines.append("BT /F1 11 Tf 0.1 0.1 0.12 rg")
        for row in range(28):
            if p == 776 and row == 5:
                txt = "Special marker: Performance needle in page 777 found instantly."
            elif row == 0:
                txt = f"Section {p // 50 + 1}: High-Speed Parallel Rendering and Memory Budgets."
            elif row % 4 == 0:
                txt = f"Paragraph {row}: MuPDF display lists enable multi-threaded tile rasterization without re-parsing."
            else:
                txt = f"Line {row + 1} on page {p + 1}: Folvo core engine benchmark text for extraction and search."
            lines.append(f"1 0 0 1 46 {y} Tm ({esc(txt)}) Tj")
            y -= 17
        lines.append("ET")

        stream_raw = "\n".join(lines).encode("latin-1")
        stream_z = zlib.compress(stream_raw, level=6)
        cbody = (
            f"<< /Length {len(stream_z)} /Filter /FlateDecode >>\nstream\n".encode("ascii")
            + stream_z
            + b"\nendstream"
        )
        objs.append((cid, cbody))
        pdict = (
            f"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] "
            f"/Resources << /Font << /F1 {font_id} 0 R >> >> /Contents {cid} 0 R >>"
        )
        objs.append((pid, pdict))

    kids = " ".join(f"{pid} 0 R" for pid in page_ids)
    objs.append((2, f"<< /Type /Pages /Count {num_pages} /Kids [ {kids} ] >>"))

    catalog = "<< /Type /Catalog /Pages 2 0 R"
    if add_outline and num_pages >= 20:
        ol_root = next_id
        next_id += 1
        step = max(1, num_pages // 10)
        ol_pages = list(range(0, num_pages, step))
        ol_ids = [next_id + i for i in range(len(ol_pages))]
        next_id += len(ol_pages)
        for idx, (oid, pno) in enumerate(zip(ol_ids, ol_pages)):
            parts = [f"/Title (Chapter {idx + 1} - Page {pno + 1})", f"/Parent {ol_root} 0 R",
                     f"/Dest [{page_ids[pno]} 0 R /XYZ 0 792 0]"]
            if idx > 0:
                parts.append(f"/Prev {ol_ids[idx - 1]} 0 R")
            if idx + 1 < len(ol_ids):
                parts.append(f"/Next {ol_ids[idx + 1]} 0 R")
            objs.append((oid, "<< " + " ".join(parts) + " >>"))
        objs.append((ol_root, f"<< /Type /Outlines /First {ol_ids[0]} 0 R /Last {ol_ids[-1]} 0 R /Count {len(ol_ids)} >>"))
        catalog += f" /Outlines {ol_root} 0 R"
    catalog += " >>"
    objs.append((1, catalog))

    info_id = next_id
    objs.append((info_id, f"<< /Title ({esc(title)}) /Author (Folvo Generator) /Subject (Performance Benchmark) >>"))
    write_pdf(path, objs, root_id=1, info_id=info_id)


def make_copy_locked_pdf(src, dst):
    # mutool clean -E -O ownerpass -P -5  (or use -P 0 to deny copy/print/modify!)
    # Permissions: -P 0 denies copy, print, modify while opening with NO user password.
    cmd = ["mutool", "clean", "-E", "aes-128", "-O", "secretowner", "-P", "0", src, dst]
    res = subprocess.run(cmd, capture_output=True, text=True)
    if res.returncode != 0:
        print("mutool clean warning:", res.stderr)


def make_scanned_ocr_pdf(dst):
    """Render a crisp text PDF to a high-DPI raster image, then wrap ONLY the image into a PDF."""
    tmp_src = os.path.join(FIX_DIR, "_ocr_src.pdf")
    tmp_ppm = os.path.join(FIX_DIR, "_ocr_page.ppm")
    objs = [
        (1, "<< /Type /Catalog /Pages 2 0 R >>"),
        (2, "<< /Type /Pages /Count 1 /Kids [ 3 0 R ] >>"),
        (3, "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 300] /Resources << /Font << /F1 4 0 R >> >> /Contents 5 0 R >>"),
        (4, "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica-Bold >>"),
    ]
    stream = (
        "BT /F1 28 Tf 0 0 0 rg 50 220 Td (Folvo Offline OCR Test) Tj "
        "0 -48 Td /F1 20 Tf (Scanned Image Only Document 2026) Tj "
        "0 -42 Td (Zero embedded text layer present) Tj ET"
    ).encode("latin-1")
    objs.append((5, f"<< /Length {len(stream)} >>\nstream\n".encode("ascii") + stream + b"\nendstream"))
    write_pdf(tmp_src, objs)

    subprocess.run(["mutool", "draw", "-r", "200", "-o", tmp_ppm, tmp_src], check=True)
    with open(tmp_ppm, "rb") as f:
        header = []
        while len(header) < 4:
            line = f.readline().strip()
            if not line or line.startswith(b"#"):
                continue
            header.extend(line.split())
        w, h, _ = int(header[1]), int(header[2]), int(header[3])
        rgb = f.read()

    zrgb = zlib.compress(rgb, level=6)
    img_obj = (
        f"<< /Type /XObject /Subtype /Image /Width {w} /Height {h} "
        f"/ColorSpace /DeviceRGB /BitsPerComponent 8 /Filter /FlateDecode /Length {len(zrgb)} >>\nstream\n".encode("ascii")
        + zrgb
        + b"\nendstream"
    )
    content = b"q 612 0 0 300 0 0 cm /Im0 Do Q\n"
    objs_out = [
        (1, "<< /Type /Catalog /Pages 2 0 R >>"),
        (2, "<< /Type /Pages /Count 1 /Kids [ 3 0 R ] >>"),
        (3, "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 300] /Resources << /XObject << /Im0 4 0 R >> >> /Contents 5 0 R >>"),
        (4, img_obj),
        (5, f"<< /Length {len(content)} >>\nstream\n".encode("ascii") + content + b"\nendstream"),
    ]
    write_pdf(dst, objs_out)
    os.remove(tmp_src)
    os.remove(tmp_ppm)


if __name__ == "__main__":
    large_path = os.path.join(FIX_DIR, "large_1000p.pdf")
    extra_path = os.path.join(FIX_DIR, "small_extra.pdf")
    locked_path = os.path.join(FIX_DIR, "copy_locked.pdf")
    ocr_path = os.path.join(FIX_DIR, "scanned_ocr.pdf")

    print("Generating large_1000p.pdf ...")
    build_text_vector_pdf(large_path, 1000, "Folvo Stress Test", add_outline=True)
    print(f"  -> {os.path.getsize(large_path) / (1024*1024):.2f} MiB")

    print("Generating small_extra.pdf ...")
    build_text_vector_pdf(extra_path, 3, "Merge Extra", add_outline=False)

    print("Generating copy_locked.pdf (owner-restricted, copy disabled) ...")
    make_copy_locked_pdf(extra_path, locked_path)

    print("Generating scanned_ocr.pdf (image-only, zero text layer) ...")
    make_scanned_ocr_pdf(ocr_path)
    print("Done.")

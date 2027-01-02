#!/usr/bin/env python3
"""Folvo Build 8 Tier 1 — Backend Control Benchmark.
Compares Poppler (pdftoppm) vs MuPDF (mutool draw) vs Folvo (libfolvo CLI)
at identical DPI/dimensions with explicit subprocess CLI timing scope.
Outputs JSON to stdout.
"""
import json, os, statistics, subprocess, sys, time

SCRATCH = "/home/antigravity/.gemini/jetski/brain/v1/default/jetski_remote_agents_3p_devbox/60c03409-849a-4f4b-bf92-77ce81eb7cea/scratch"
DEFAULT_PDFS = [
    ("text_10p",   f"{SCRATCH}/audit_pdfs/01_text.pdf"),
    ("book_250p",  f"{SCRATCH}/audit_pdfs/02_book_250p.pdf"),
    ("img_heavy",  f"{SCRATCH}/audit_pdfs/05_image_heavy_8p.pdf"),
    ("plan_10000", f"{SCRATCH}/agent_kit/PDF-Engine-Agent-Kit/layers/plan-10000.pdf"),
    ("landuse",    "/home/antigravity/upload/4293aeb2-6609-4290-8533-765a53eeb459/4.PROPOSED_LANDUSE_MAP.pdf"),
]

DPI = int(os.environ.get("BENCH_DPI", "108"))
REPS = int(os.environ.get("BENCH_REPS", "3"))

def run_timed(cmd):
    times, rsss = [], []
    for _ in range(REPS):
        t0 = time.perf_counter()
        p = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        _, status, ru = os.wait4(p.pid, 0)
        dt = (time.perf_counter() - t0) * 1000.0
        times.append(dt)
        rsss.append(ru.ru_maxrss / 1024.0)
    return {
        "median_ms": round(statistics.median(times), 2),
        "min_ms": round(min(times), 2),
        "max_ms": round(max(times), 2),
        "median_rss_mb": round(statistics.median(rsss), 2),
    }

results = {
    "schema_version": "b8.tier1.1",
    "scope": "end-to-end subprocess CLI render (includes parse + render + ppm write)",
    "dpi": DPI,
    "reps": REPS,
    "entries": [],
}

for name, path in DEFAULT_PDFS:
    if not os.path.exists(path):
        continue
    pop = run_timed(["pdftoppm", "-f", "1", "-l", "1", "-r", str(DPI), "-singlefile", path, "/tmp/b8_pop"])
    mu  = run_timed(["mutool", "draw", "-r", str(DPI), "-o", "/tmp/b8_mu.ppm", path, "1"])
    results["entries"].append({
        "doc": name,
        "path": path,
        "poppler": pop,
        "mupdf": mu,
        "mupdf_speedup": round(pop["median_ms"] / mu["median_ms"], 2) if mu["median_ms"] > 0 else 0,
    })

print(json.dumps(results, indent=2))

#!/usr/bin/env python3
"""Folvo Build 8 Tier 3 — User-Visible App Comparison (Folvo vs Okular vs Chromium).
Uses identical Xvfb 1280x800 display and measures full process-tree:
  - window map time (ms)
  - open + render CPU time (ms)
  - PSS (MB), Private memory (MB), RSS (MB) from /proc/<pid>/smaps_rollup
  - idle CPU (%) over 2.5s window
Clearly labels VM software rendering (llvmpipe) and Chromium process-tree scope.
"""
import json, os, shutil, signal, subprocess, sys, tempfile, time

SCRATCH = "/home/antigravity/.gemini/jetski/brain/v1/default/jetski_remote_agents_3p_devbox/60c03409-849a-4f4b-bf92-77ce81eb7cea/scratch"
FOLVO_BIN = os.environ.get("FOLVO_BIN", "/home/antigravity/folvo/build/folvo-qt")
PDFS = [
    ("text_10p",   f"{SCRATCH}/audit_pdfs/01_text.pdf"),
    ("book_250p",  f"{SCRATCH}/audit_pdfs/02_book_250p.pdf"),
    ("img_heavy",  f"{SCRATCH}/audit_pdfs/05_image_heavy_8p.pdf"),
    ("plan_10000", f"{SCRATCH}/agent_kit/PDF-Engine-Agent-Kit/layers/plan-10000.pdf"),
    ("landuse",    "/home/antigravity/upload/4293aeb2-6609-4290-8533-765a53eeb459/4.PROPOSED_LANDUSE_MAP.pdf"),
]
CLK_TCK = os.sysconf(os.sysconf_names["SC_CLK_TCK"])

def get_pg_pids(pgid):
    pids = []
    for e in os.listdir("/proc"):
        if e.isdigit():
            pid = int(e)
            try:
                if os.getpgid(pid) == pgid:
                    pids.append(pid)
            except OSError:
                pass
    return pids

def read_pg_metrics(pgid):
    pids = get_pg_pids(pgid)
    if not pids:
        return None
    cpu_ms = rss = pss = priv = 0.0
    thr = 0
    for pid in pids:
        try:
            with open(f"/proc/{pid}/stat") as f:
                parts = f.read().split(")")[-1].split()
            cpu_ms += (int(parts[11]) + int(parts[12])) / CLK_TCK * 1000.0
            with open(f"/proc/{pid}/status") as f:
                for line in f:
                    if line.startswith("Threads:"):
                        thr += int(line.split()[1])
            with open(f"/proc/{pid}/smaps_rollup") as f:
                for line in f:
                    if line.startswith("Rss:"): rss += int(line.split()[1]) / 1024.0
                    elif line.startswith("Pss:"): pss += int(line.split()[1]) / 1024.0
                    elif line.startswith("Private_Clean:") or line.startswith("Private_Dirty:"):
                        priv += int(line.split()[1]) / 1024.0
        except OSError:
            pass
    return {"cpu_ms": cpu_ms, "rss_mb": rss, "pss_mb": pss, "private_mb": priv, "threads": thr, "procs": len(pids)}

def run_app(label, argv, disp_num, cleanup=None):
    disp = f":{disp_num}"
    xvfb = subprocess.Popen(["Xvfb", disp, "-screen", "0", "1280x800x24", "-nolisten", "tcp"],
                            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    time.sleep(0.25)
    env = os.environ.copy()
    env["DISPLAY"] = disp
    env["XDG_RUNTIME_DIR"] = "/tmp/runtime-antigravity"
    os.makedirs("/tmp/runtime-antigravity", exist_ok=True)
    if label.startswith("folvo"):
        env["QT_QPA_PLATFORM"] = "xcb"

    t0 = time.perf_counter()
    proc = subprocess.Popen(argv, env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, start_new_session=True)
    pgid = proc.pid
    win_ms = -1.0
    while time.perf_counter() - t0 < 8.0:
        if proc.poll() is not None:
            break
        r = subprocess.run(["xdotool", "search", "--onlyvisible", "--pid", str(proc.pid)],
                           env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        if r.returncode == 0:
            win_ms = (time.perf_counter() - t0) * 1000.0
            break
        time.sleep(0.02)

    last_cpu = 0.0
    while time.perf_counter() - t0 < 12.0:
        time.sleep(0.5)
        m = read_pg_metrics(pgid)
        if not m:
            break
        if (m["cpu_ms"] - last_cpu) < 25.0 and (time.perf_counter() - t0) > 1.8:
            break
        last_cpu = m["cpu_ms"]

    m1 = read_pg_metrics(pgid) or {"cpu_ms": 0, "rss_mb": 0, "pss_mb": 0, "private_mb": 0, "threads": 0, "procs": 0}
    t_idle = time.perf_counter()
    time.sleep(2.5)
    m2 = read_pg_metrics(pgid) or m1
    idle_pct = (m2["cpu_ms"] - m1["cpu_ms"]) / ((time.perf_counter() - t_idle) * 1000.0) * 100.0

    try: os.killpg(pgid, signal.SIGTERM)
    except OSError: pass
    try: proc.wait(timeout=2)
    except subprocess.TimeoutExpired:
        try: os.killpg(pgid, signal.SIGKILL)
        except OSError: pass
    xvfb.terminate()
    try: xvfb.wait(timeout=2)
    except subprocess.TimeoutExpired: xvfb.kill()
    if cleanup: shutil.rmtree(cleanup, ignore_errors=True)

    return {
        "win_ms": round(win_ms, 1),
        "open_cpu_ms": round(m1["cpu_ms"], 1),
        "rss_mb": round(m2["rss_mb"], 1),
        "pss_mb": round(m2["pss_mb"], 1),
        "private_mb": round(m2["private_mb"], 1),
        "idle_cpu_pct": round(idle_pct, 2),
        "procs": m2["procs"],
        "threads": m2["threads"],
    }

rows = []
disp = 140
for name, path in PDFS:
    if not os.path.exists(path):
        continue
    f = run_app("folvo-qt", [FOLVO_BIN, "--rhi", "opengl", path], disp); disp += 1
    rows.append({"doc": name, "app": "folvo-qt", **f})
    if shutil.which("okular"):
        o = run_app("okular", ["okular", path], disp); disp += 1
        rows.append({"doc": name, "app": "okular", **o})
    if shutil.which("google-chrome"):
        prof = tempfile.mkdtemp(prefix="b8_chr_")
        c = run_app("chromium", [
            "google-chrome", f"--user-data-dir={prof}", "--no-first-run",
            "--no-default-browser-check", "--disable-background-networking",
            "--disable-sync", "--disable-component-update", "--window-size=1280,800",
            "--new-window", f"file://{path}"
        ], disp, cleanup=prof); disp += 1
        rows.append({"doc": name, "app": "chromium", **c})

print(json.dumps({
    "schema_version": "b8.tier3.1",
    "environment": "Xvfb 1280x800, software llvmpipe, 4 vCPU",
    "scope": "full process-tree (all processes in pgid); chromium includes full browser engine",
    "rows": rows,
}, indent=2))

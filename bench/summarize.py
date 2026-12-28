#!/usr/bin/env python3
"""summarize.py — aggregate GAK benchmark capture_run.sh output directories.

Usage:
    summarize.py <outdir> [<outdir> ...] [--json]

Reads (per outdir, all optional / best-effort):
    latency.txt        SurfaceFlinger --latency dump (preferred source)
    latency_pkg.txt    SurfaceFlinger --latency <pkg> (fallback)
    framestats.txt     dumpsys gfxinfo <pkg> framestats (fallback source)
    thermals.csv       time,epoch_s,battery_temp_c,cpu_temp_c,soc_temp_c,battery_level,thermal_status
    battery_before.txt / battery_after.txt   dumpsys battery dumps
    logcat.txt         FgMetrics key=value lines
    meta.txt           mode=... duration_sec=... elapsed_sec=...

Writes summary.csv into every outdir and prints a Markdown table (or JSON with --json).

Assumptions documented:
  * SurfaceFlinger latency rows are (refresh_period_ns, desired_present_ns, actual_present_ns);
    frame intervals are deltas of actual-present timestamps, converted ns -> ms. Rows with
    actual-present <= 0 (pending) or >= 2**63-1 (INT64_MAX sentinel) are ignored. The layer
    block with the most valid intervals wins (no-arg --latency may print several layers).
  * gfxinfo framestats rows are CSV: Flags(0), IntendedVsync(1), FrameCompleted(2), ...
    If a header names a FrameCompleted column we use that index, otherwise column 2
    (per the bench contract). Intervals are deltas of FrameCompleted.
  * Intervals <= 0 ms or > 1000 ms are outliers and dropped.
  * Output target is 60 FPS (16.667 ms) for every mode; jank = interval > 1.5 x target.
  * Pass/fail thresholds:
      off          p95 <= 20 ms
      passthrough  p95 <= 20 ms and jank < 3%
      blend        p95 <= 20 ms and (p95 vs off p95) delta <= +15% when an off run is present
      flow         p95 <= 20 ms and jank < 3% and total_fg_gpu_ms < 4.0 ms (if metrics present)
"""

from __future__ import annotations

import argparse
import csv
import json
import math
import os
import re
import sys
from pathlib import Path

INT64_MAX = (1 << 63) - 1
TARGET_MS = 1000.0 / 60.0
MODES = ("off", "passthrough", "blend", "flow")

CSV_FIELDS = [
    "mode", "outdir", "frames", "fps", "p50_ms", "p95_ms", "p99_ms", "jank_pct",
    "target_ms", "temp_peak_c", "temp_avg_c", "battery_before", "battery_after",
    "drain_pct", "pct_per_hour", "bypass", "scene_cut", "black_held",
    "gpu_total_ms", "flow_gpu_ms", "warp_gpu_ms", "ingest_gpu_ms",
    "frame_source", "delta_vs_off_pct", "pass", "notes",
]


# --------------------------------------------------------------------------- helpers
def read_text(path: Path) -> str:
    try:
        return path.read_text(encoding="utf-8", errors="replace")
    except OSError:
        return ""


def percentile(sorted_vals, q):
    """Linear-interpolated percentile (numpy default), q in [0, 100]."""
    if not sorted_vals:
        return None
    if len(sorted_vals) == 1:
        return float(sorted_vals[0])
    k = (len(sorted_vals) - 1) * (q / 100.0)
    f = math.floor(k)
    c = math.ceil(k)
    if f == c:
        return float(sorted_vals[int(k)])
    return sorted_vals[f] + (sorted_vals[c] - sorted_vals[f]) * (k - f)


def intervals_to_stats(intervals_ms):
    vals = sorted(d for d in intervals_ms if 0.0 < d <= 1000.0)
    n = len(vals)
    if n == 0:
        return None
    mean = sum(vals) / n
    jank = sum(1 for v in vals if v > 1.5 * TARGET_MS)
    return {
        "frames": n,
        "fps": (1000.0 / mean) if mean > 0 else None,
        "p50_ms": percentile(vals, 50),
        "p95_ms": percentile(vals, 95),
        "p99_ms": percentile(vals, 99),
        "jank_pct": (jank / n) * 100.0,
        "min_ms": vals[0],
        "max_ms": vals[-1],
    }


# --------------------------------------------------------------------------- latency.txt
def parse_sf_latency(text: str):
    """Return (intervals_ms, n_blocks, best_block_index)."""
    blocks = []
    cur = None
    for raw in text.splitlines():
        line = raw.strip()
        if not line:
            continue
        parts = line.split()
        if len(parts) == 1:
            try:
                int(parts[0])
            except ValueError:
                cur = None
                continue
            cur = []
            blocks.append(cur)
            continue
        if cur is None or len(parts) < 3:
            continue
        try:
            refresh, desired, actual = int(parts[0]), int(parts[1]), int(parts[2])
        except ValueError:
            continue
        if actual <= 0 or actual >= INT64_MAX:
            continue
        cur.append(actual)

    best = []
    best_idx = -1
    for idx, rows in enumerate(blocks):
        uniq = sorted(set(rows))
        deltas = [(b - a) / 1e6 for a, b in zip(uniq, uniq[1:])]
        deltas = [d for d in deltas if 0.0 < d <= 1000.0]
        if len(deltas) > len(best):
            best = deltas
            best_idx = idx
    return best, len(blocks), best_idx


# --------------------------------------------------------------------------- framestats.txt
def parse_gfx_framestats(text: str):
    """Return (intervals_ms, rows_seen)."""
    lines = text.splitlines()
    intervals = []
    rows_seen = 0
    i = 0
    in_profile = False
    frame_completed_idx = 2  # documented fallback: Flags(0), IntendedVsync(1), FrameCompleted(2)
    while i < len(lines):
        line = lines[i].strip()
        i += 1
        if "---PROFILEDATA---" in line:
            in_profile = not in_profile
            if in_profile and i < len(lines):
                header = [h.strip() for h in lines[i].strip().split(",")]
                if "FrameCompleted" in header:
                    frame_completed_idx = header.index("FrameCompleted")
                    i += 1  # skip header line
                elif header and header[0].lower() == "flags":
                    i += 1  # skip header line even if we use fallback index
            continue
        if not in_profile:
            continue
        parts = line.split(",")
        if len(parts) <= max(2, frame_completed_idx):
            continue
        if not parts[0].strip().lstrip("-").isdigit():
            continue
        try:
            completed = int(parts[frame_completed_idx].strip())
        except ValueError:
            continue
        if completed <= 0 or completed >= INT64_MAX:
            continue
        rows_seen += 1
        intervals.append(completed)

    uniq = sorted(set(intervals))
    deltas = [(b - a) / 1e6 for a, b in zip(uniq, uniq[1:])]
    deltas = [d for d in deltas if 0.0 < d <= 1000.0]
    return deltas, rows_seen


# --------------------------------------------------------------------------- thermals / battery / meta / logcat
def parse_thermals(path: Path):
    temps = []
    statuses = []
    if not path.is_file():
        return None
    try:
        with path.open("r", encoding="utf-8", errors="replace", newline="") as fh:
            reader = csv.DictReader(fh)
            for row in reader:
                row_temps = []
                for key in ("battery_temp_c", "cpu_temp_c", "soc_temp_c"):
                    raw = (row.get(key) or "").strip()
                    if not raw:
                        continue
                    try:
                        v = float(raw)
                    except ValueError:
                        continue
                    # plausible device temperature range only
                    if -40.0 <= v <= 150.0:
                        row_temps.append(v)
                if row_temps:
                    temps.append(max(row_temps))
                st = (row.get("thermal_status") or "").strip()
                if st:
                    try:
                        statuses.append(int(float(st)))
                    except ValueError:
                        pass
    except OSError:
        return None
    if not temps:
        return None
    return {
        "temp_peak_c": max(temps),
        "temp_avg_c": sum(temps) / len(temps),
        "temp_samples": len(temps),
        "thermal_status_max": max(statuses) if statuses else None,
    }


def parse_battery_level(path: Path):
    text = read_text(path) if path.is_file() else ""
    m = re.search(r"level:\s*(-?\d+)", text)
    if not m:
        return None
    v = int(m.group(1))
    return v if 0 <= v <= 100 else None


def parse_meta(path: Path):
    meta = {}
    text = read_text(path) if path.is_file() else ""
    for line in text.splitlines():
        if "=" in line:
            k, v = line.split("=", 1)
            meta[k.strip()] = v.strip()
    return meta


FGMETRICS_RE = re.compile(r"FgMetrics", re.IGNORECASE)
KV_RE = re.compile(r"([A-Za-z_][A-Za-z0-9_]*)\s*=\s*(-?\d+(?:\.\d+)?)")

COUNTER_KEYS = {
    "frames_ingested": ("frames_ingested", "ingested"),
    "frames_presented_real": ("frames_presented_real", "presented_real", "real"),
    "frames_presented_interp": ("frames_presented_interp", "presented_interp", "interp"),
    "frames_bypassed": ("frames_bypassed", "bypassed", "bypass"),
    "frames_scene_cut": ("frames_scene_cut", "scene_cut", "scenecut"),
    "frames_black_held": ("frames_black_held", "black_held", "blackheld"),
    "total_fg_gpu_ms": ("total_fg_gpu_ms",),
    "flow_gpu_ms": ("flow_gpu_ms",),
    "warp_gpu_ms": ("warp_gpu_ms",),
    "ingest_gpu_ms": ("ingest_gpu_ms",),
}


def parse_logcat_metrics(path: Path):
    text = read_text(path) if path.is_file() else ""
    snapshots = []
    for line in text.splitlines():
        if not FGMETRICS_RE.search(line):
            continue
        pairs = {}
        for k, v in KV_RE.findall(line):
            try:
                pairs[k] = float(v)
            except ValueError:
                pass
        if pairs:
            snapshots.append(pairs)

    result = {
        "metrics_lines": len(snapshots),
        "bypass": None,
        "scene_cut": None,
        "black_held": None,
        "frames_ingested": None,
        "frames_presented_real": None,
        "frames_presented_interp": None,
        "total_fg_gpu_ms": None,
        "flow_gpu_ms": None,
        "warp_gpu_ms": None,
        "ingest_gpu_ms": None,
    }
    merged_last = {}
    for snap in snapshots:
        for canon, aliases in COUNTER_KEYS.items():
            for alias in aliases:
                if alias in snap:
                    merged_last[canon] = snap[alias]
                    break
    for canon in COUNTER_KEYS:
        if canon in merged_last:
            result[canon] = merged_last[canon]
    result["bypass"] = merged_last.get("frames_bypassed", merged_last.get("bypass"))
    result["scene_cut"] = merged_last.get("frames_scene_cut", merged_last.get("scene_cut"))
    result["black_held"] = merged_last.get("frames_black_held", merged_last.get("black_held"))
    for key in ("frames_ingested", "frames_presented_real", "frames_presented_interp"):
        result[key] = merged_last.get(key)
    # gpu timings: keep the worst (max) total seen across FgMetrics snapshots
    gpu_totals = []
    flow_gpus = []
    warp_gpus = []
    ingest_gpus = []
    for snap in snapshots:
        for src, dst in (("total_fg_gpu_ms", gpu_totals), ("flow_gpu_ms", flow_gpus),
                         ("warp_gpu_ms", warp_gpus), ("ingest_gpu_ms", ingest_gpus)):
            if src in snap:
                dst.append(snap[src])
    if gpu_totals:
        result["total_fg_gpu_ms"] = max(gpu_totals)
    if flow_gpus:
        result["flow_gpu_ms"] = max(flow_gpus)
    if warp_gpus:
        result["warp_gpu_ms"] = max(warp_gpus)
    if ingest_gpus:
        result["ingest_gpu_ms"] = max(ingest_gpus)
    return result


# --------------------------------------------------------------------------- per-outdir summary
def guess_mode(outdir: Path, meta):
    m = (meta.get("mode") or "").strip().lower()
    if m in MODES:
        return m
    name = outdir.name.lower()
    for mode in MODES:
        if name == mode or name.startswith(mode + "_") or name.startswith(mode + "-"):
            return mode
    return "unknown"


def fmt_num(v, nd=2):
    if v is None:
        return None
    return round(float(v), nd)


def summarize_outdir(outdir: Path):
    meta = parse_meta(outdir / "meta.txt")
    mode = guess_mode(outdir, meta)

    # Frame intervals: prefer SurfaceFlinger latency, fallback to gfxinfo framestats.
    latency_text = read_text(outdir / "latency.txt")
    intervals, n_blocks, best_idx = parse_sf_latency(latency_text)
    source = "SurfaceFlinger --latency"
    if len(intervals) < 2:
        pkg_text = read_text(outdir / "latency_pkg.txt")
        if pkg_text.strip():
            p_intervals, p_blocks, p_idx = parse_sf_latency(pkg_text)
            if len(p_intervals) > len(intervals):
                intervals, n_blocks, best_idx = p_intervals, p_blocks, p_idx
                source = "SurfaceFlinger --latency <pkg>"
    if len(intervals) < 2:
        fs_intervals, _rows = parse_gfx_framestats(read_text(outdir / "framestats.txt"))
        if len(fs_intervals) > len(intervals):
            intervals = fs_intervals
            source = "gfxinfo framestats"

    stats = intervals_to_stats(intervals)
    therm = parse_thermals(outdir / "thermals.csv") or {}
    bat_before = parse_battery_level(outdir / "battery_before.txt")
    bat_after = parse_battery_level(outdir / "battery_after.txt")
    metrics = parse_logcat_metrics(outdir / "logcat.txt")

    duration = None
    for key in ("elapsed_sec", "duration_sec"):
        try:
            v = float(meta.get(key, ""))
            if v > 0:
                duration = v
                break
        except ValueError:
            continue

    drain = None
    pct_per_hour = None
    if bat_before is not None and bat_after is not None:
        drain = bat_before - bat_after
        if duration:
            pct_per_hour = drain * 3600.0 / duration

    notes = []
    if stats is None:
        notes.append("no frame data")
    if stats is not None and n_blocks > 1 and source.startswith("SurfaceFlinger"):
        notes.append(f"picked latency layer block #{best_idx}")
    if source == "gfxinfo framestats":
        notes.append("fallback framestats")
    if therm.get("thermal_status_max") is not None and therm["thermal_status_max"] >= 3:
        notes.append(f"thermal_status_max={therm['thermal_status_max']}")

    entry = {
        "mode": mode,
        "outdir": str(outdir),
        "frames": stats["frames"] if stats else 0,
        "fps": fmt_num(stats["fps"], 1) if stats else None,
        "p50_ms": fmt_num(stats["p50_ms"], 2) if stats else None,
        "p95_ms": fmt_num(stats["p95_ms"], 2) if stats else None,
        "p99_ms": fmt_num(stats["p99_ms"], 2) if stats else None,
        "jank_pct": fmt_num(stats["jank_pct"], 2) if stats else None,
        "target_ms": round(TARGET_MS, 3),
        "temp_peak_c": fmt_num(therm.get("temp_peak_c"), 1),
        "temp_avg_c": fmt_num(therm.get("temp_avg_c"), 1),
        "battery_before": bat_before,
        "battery_after": bat_after,
        "drain_pct": drain,
        "pct_per_hour": fmt_num(pct_per_hour, 2),
        "bypass": metrics["bypass"],
        "scene_cut": metrics["scene_cut"],
        "black_held": metrics["black_held"],
        "gpu_total_ms": fmt_num(metrics["total_fg_gpu_ms"], 3),
        "flow_gpu_ms": fmt_num(metrics["flow_gpu_ms"], 3),
        "warp_gpu_ms": fmt_num(metrics["warp_gpu_ms"], 3),
        "ingest_gpu_ms": fmt_num(metrics["ingest_gpu_ms"], 3),
        "frame_source": source,
        "delta_vs_off_pct": None,
        "pass": "FAIL",
        "notes": "; ".join(notes),
        "_metrics_lines": metrics["metrics_lines"],
    }
    return entry


def apply_criteria(entries):
    off_p95 = None
    for e in entries:
        if e["mode"] == "off" and e["p95_ms"] is not None:
            off_p95 = e["p95_ms"]
            break

    for e in entries:
        mode = e["mode"]
        p95 = e["p95_ms"]
        jank = e["jank_pct"]
        notes = [e["notes"]] if e["notes"] else []

        if mode == "blend" and p95 is not None and off_p95 not in (None, 0):
            e["delta_vs_off_pct"] = fmt_num((p95 - off_p95) / off_p95 * 100.0, 1)
        else:
            e["delta_vs_off_pct"] = None

        if p95 is None:
            e["pass"] = "FAIL"
            notes.append("missing frame intervals")
            e["notes"] = "; ".join(notes)
            continue

        if mode == "off":
            ok = p95 <= 20.0
            reasons = [] if ok else ["p95>20ms"]
        elif mode == "passthrough":
            ok = p95 <= 20.0 and jank is not None and jank < 3.0
            reasons = []
            if p95 > 20.0:
                reasons.append("p95>20ms")
            if jank is None or jank >= 3.0:
                reasons.append("jank>=3%")
        elif mode == "blend":
            delta = e["delta_vs_off_pct"]
            ok = p95 <= 20.0 and (delta is None or delta <= 15.0)
            reasons = []
            if p95 > 20.0:
                reasons.append("p95>20ms")
            if delta is not None and delta > 15.0:
                reasons.append("delta_vs_off>15%")
            if delta is None:
                notes.append("no off run: delta check skipped")
        elif mode == "flow":
            gpu = e["gpu_total_ms"]
            ok = p95 <= 20.0 and jank is not None and jank < 3.0 and (gpu is None or gpu < 4.0)
            reasons = []
            if p95 > 20.0:
                reasons.append("p95>20ms")
            if jank is None or jank >= 3.0:
                reasons.append("jank>=3%")
            if gpu is not None and gpu >= 4.0:
                reasons.append("gpu_total>=4.0ms")
            if gpu is None:
                notes.append("no FgMetrics gpu_total: gpu check skipped")
        else:
            ok = False
            reasons = ["unknown mode"]

        e["pass"] = "PASS" if ok else "FAIL"
        if reasons:
            notes.append(",".join(reasons))
        e["notes"] = "; ".join(notes)


# --------------------------------------------------------------------------- output
def md_row(e):
    def cell(v):
        return "n/a" if v is None or v == "" else str(v)
    return "| " + " | ".join([
        e["mode"], cell(e["frames"]), cell(e["fps"]), cell(e["p50_ms"]), cell(e["p95_ms"]),
        cell(e["p99_ms"]), cell(e["jank_pct"]), cell(e["temp_peak_c"]), cell(e["pct_per_hour"]),
        cell(e["bypass"]), cell(e["scene_cut"]), cell(e["gpu_total_ms"]),
        cell(e["delta_vs_off_pct"]), e["pass"],
    ]) + " |"


def print_markdown(entries):
    header = ("| mode | frames | FPS | p50 ms | p95 ms | p99 ms | jank % | peak °C | "
              "%/h | bypass | scene_cut | GPU total ms | p95 delta vs off % | result |")
    sep = "|" + "---|" * 14
    print(header)
    print(sep)
    for e in entries:
        print(md_row(e))
    print()
    print("Thresholds: off p95<=20ms; passthrough p95<=20ms & jank<3%; "
          "blend p95<=20ms & p95 delta vs off<=15%; flow p95<=20ms & jank<3% & total_fg_gpu_ms<4.0ms (if present).")
    for e in entries:
        print(f"- {e['outdir']}: source={e['frame_source']}; notes={e['notes'] or '-'}")


def write_csv(outdirs, entries):
    by_dir = {str(Path(d)): e for d, e in zip(outdirs, entries)}
    for outdir in outdirs:
        e = by_dir[str(Path(outdir))]
        row = {k: ("" if e.get(k) is None else e.get(k)) for k in CSV_FIELDS}
        target = Path(outdir) / "summary.csv"
        with target.open("w", encoding="utf-8", newline="") as fh:
            w = csv.DictWriter(fh, fieldnames=CSV_FIELDS)
            w.writeheader()
            w.writerow(row)


def main(argv=None):
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    except (AttributeError, ValueError):
        pass
    ap = argparse.ArgumentParser(description="Summarize GAK bench capture output directories.")
    ap.add_argument("outdirs", nargs="+", help="capture_run.sh output directory")
    ap.add_argument("--json", action="store_true", help="emit JSON instead of Markdown")
    args = ap.parse_args(argv)

    outdirs = []
    for raw in args.outdirs:
        p = Path(raw)
        if not p.is_dir():
            print(f"ERROR: not a directory: {raw}", file=sys.stderr)
            return 2
        outdirs.append(p)

    entries = [summarize_outdir(d) for d in outdirs]
    apply_criteria(entries)

    for e in entries:
        e.pop("_metrics_lines", None)

    write_csv(outdirs, entries)

    if args.json:
        print(json.dumps(entries, indent=2, ensure_ascii=False))
    else:
        print_markdown(entries)
    return 0


if __name__ == "__main__":
    sys.exit(main())

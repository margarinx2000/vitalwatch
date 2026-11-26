#!/usr/bin/env python3
"""Latency + recovery charts from the VitalWatch on-target logs.

Parses the console captures produced on the QNX target:

  * vm/output/alarm.log    - [alarmd] sensor->alarm latency summary
                             lines + 8-bucket histograms, and the
                             per-alarm lat=...us values;
  * vm/output/watchdog.log - [watchdog] FAULT DETECTED / RESTARTED
                             pairs, timed by the (+elapsed) stamps.

Prints a text report (stats + ASCII histogram + recovery table) to
stdout and, unless --svg is given a different path, writes an SVG
bar chart of the final latency histogram to
vm/output/latency-chart.svg - ready to drop into the Devpost
write-up. Python standard library only.
"""
import argparse
import os
import re
import sys

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

SUMMARY_RE = re.compile(
    r"sensor->alarm latency: n=(\d+) min=(\d+)us mean=(\d+)us max=(\d+)us")
BUCKET_RE = re.compile(r"\[alarmd\]\s{2,}(\S+us)\s+(\d+)\b")
ALARM_RE = re.compile(
    r"ALARM (WARNING|CRITICAL): (\w+)=([\d.]+).*?lat=(\d+)us")
STAMP_RE = re.compile(r"\(\+\s*([\d.]+)s\)")
FAULT_RE = re.compile(r"FAULT DETECTED: (\w+) \(pid \d+\) is (DEAD|STALLED)")
RESTART_RE = re.compile(
    r"RESTARTED (\w+) -> pid \d+ \((?:dependency: [^;]*; )?restart #(\d+)"
    r"(?:, ([\d.]+)s after detection)?\)")


def parse_alarm_log(path):
    summaries = []          # (n, min, mean, max) per histogram printout
    last_buckets = []       # buckets of the final complete block
    pending = []
    alarm_lats = []         # (level, param, value, lat_us)
    with open(path, errors="replace") as f:
        for line in f:
            m = SUMMARY_RE.search(line)
            if m:
                summaries.append(tuple(int(g) for g in m.groups()))
                pending = []
                continue
            m = BUCKET_RE.search(line)
            if m and summaries:
                pending.append((m.group(1), int(m.group(2))))
                if len(pending) == 8:
                    last_buckets = pending
                    pending = []
                continue
            m = ALARM_RE.search(line)
            if m:
                alarm_lats.append((m.group(1), m.group(2), m.group(3),
                                   int(m.group(4))))
    return summaries, last_buckets, alarm_lats


def parse_watchdog_log(path):
    """Pair each FAULT DETECTED with the next RESTARTED of the same
    component; recovery time = difference of the (+elapsed) stamps."""
    events = []             # dicts: comp, kind, detect_s, restart_s
    open_faults = {}
    restarts_total = {}
    with open(path, errors="replace") as f:
        for line in f:
            stamp = STAMP_RE.search(line)
            t = float(stamp.group(1)) if stamp else None
            m = FAULT_RE.search(line)
            if m and t is not None:
                open_faults[m.group(1)] = (m.group(2), t)
                continue
            m = RESTART_RE.search(line)
            if m:
                comp = m.group(1)
                restarts_total[comp] = restarts_total.get(comp, 0) + 1
                if comp in open_faults and t is not None:
                    kind, t0 = open_faults.pop(comp)
                    events.append({"comp": comp, "kind": kind,
                                   "detect_s": t0, "restart_s": t,
                                   "recovery_s": t - t0})
    return events, restarts_total


def ascii_histogram(buckets, width=40):
    if not buckets:
        return "(no histogram block found)"
    peak = max(c for _, c in buckets) or 1
    lines = []
    for label, count in buckets:
        bar = "#" * (count * width // peak)
        lines.append("  %-12s %6d %s" % (label, count, bar))
    return "\n".join(lines)


def svg_chart(buckets, summary, path):
    n, mn, mean, mx = summary
    peak = max(c for _, c in buckets) or 1
    W, H = 760, 420
    top, bottom, left, right = 64, 56, 70, 20
    plot_h = H - top - bottom
    plot_w = W - left - right
    bw = plot_w / len(buckets)
    parts = [
        '<svg xmlns="http://www.w3.org/2000/svg" width="%d" height="%d" '
        'viewBox="0 0 %d %d">' % (W, H, W, H),
        '<rect width="%d" height="%d" fill="#ffffff"/>' % (W, H),
        '<text x="%d" y="28" font-family="sans-serif" font-size="17" '
        'font-weight="bold">VitalWatch sensor-&gt;alarm latency '
        '(QNX 8.0 under QEMU)</text>' % left,
        '<text x="%d" y="50" font-family="sans-serif" font-size="13" '
        'fill="#444">n=%d readings, min=%dus, mean=%dus, max=%dus '
        '(alarmd histogram, on-target)</text>' % (left, n, mn, mean, mx),
    ]
    for i, (label, count) in enumerate(buckets):
        h = plot_h * count / peak
        x = left + i * bw + 4
        y = top + (plot_h - h)
        parts.append(
            '<rect x="%.1f" y="%.1f" width="%.1f" height="%.1f" '
            'fill="#2b6cb0"/>' % (x, y, bw - 8, h))
        parts.append(
            '<text x="%.1f" y="%.1f" font-family="sans-serif" '
            'font-size="12" text-anchor="middle">%d</text>'
            % (x + (bw - 8) / 2, y - 5, count))
        parts.append(
            '<text x="%.1f" y="%d" font-family="sans-serif" font-size="11" '
            'text-anchor="middle" fill="#333">%s</text>'
            % (x + (bw - 8) / 2, top + plot_h + 18, label))
    parts.append(
        '<line x1="%d" y1="%d" x2="%d" y2="%d" stroke="#999"/>'
        % (left, top + plot_h, left + plot_w, top + plot_h))
    parts.append("</svg>")
    with open(path, "w") as f:
        f.write("\n".join(parts) + "\n")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--alarm-log",
                    default=os.path.join(REPO, "vm/output/alarm.log"))
    ap.add_argument("--watchdog-log",
                    default=os.path.join(REPO, "vm/output/watchdog.log"))
    ap.add_argument("--svg",
                    default=os.path.join(REPO, "vm/output/latency-chart.svg"))
    args = ap.parse_args()

    summaries, buckets, alarm_lats = parse_alarm_log(args.alarm_log)
    events, restarts_total = parse_watchdog_log(args.watchdog_log)

    print("== VitalWatch on-target latency (from %s) =="
          % os.path.basename(args.alarm_log))
    if summaries:
        n, mn, mean, mx = summaries[-1]
        print("final histogram: n=%d min=%dus mean=%dus max=%dus "
              "(%d histogram printouts in log)" % (n, mn, mean, mx,
                                                   len(summaries)))
        print(ascii_histogram(buckets))
        if buckets:
            svg_chart(buckets, summaries[-1], args.svg)
            print("SVG chart written: %s" % args.svg)
    else:
        print("no latency summary found")
    if alarm_lats:
        lats = [lat for *_x, lat in alarm_lats]
        print("alarm events with measured latency: %d "
              "(min %dus, max %dus)"
              % (len(lats), min(lats), max(lats)))
        for level, param, value, lat in alarm_lats:
            print("  %-8s %s=%s lat=%dus" % (level, param, value, lat))

    print()
    print("== Watchdog fault recovery (from %s) =="
          % os.path.basename(args.watchdog_log))
    if events:
        print("  %-9s %-8s %10s %10s %10s" % ("component", "fault",
                                              "detect@", "restart@",
                                              "recovery"))
        for e in events:
            print("  %-9s %-8s %9.2fs %9.2fs %9.2fs"
                  % (e["comp"], e["kind"], e["detect_s"], e["restart_s"],
                     e["recovery_s"]))
        rec = [e["recovery_s"] for e in events]
        print("  recovery: min %.2fs, mean %.2fs, max %.2fs over %d "
              "paired faults" % (min(rec), sum(rec) / len(rec), max(rec),
                                 len(rec)))
    else:
        print("no paired FAULT/RESTARTED events found")
    if restarts_total:
        print("  total restarts per component: %s"
              % ", ".join("%s x%d" % kv
                          for kv in sorted(restarts_total.items())))
    return 0


if __name__ == "__main__":
    sys.exit(main())

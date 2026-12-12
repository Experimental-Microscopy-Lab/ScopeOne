"""Where a processed frame spends its time in ScopeOne: joins the stage file (submit, pstart, pend,
pflush, per frame index) with the draw probe (processed frames drawn, with frame index and the
time Micro-Manager received them). Medians in ms, per window of scopeone_live.py.

    python path_stages.py [data/path.txt] [data/probe.txt] [result tag, default _path]
"""
import statistics
import sys
from collections import defaultdict

path = sys.argv[1] if len(sys.argv) > 1 else "data/path.txt"
probe = sys.argv[2] if len(sys.argv) > 2 else "data/probe.txt"
stamps = defaultdict(dict)
for line in open(path):
    stage, ns, idx = line.split()
    stamps[int(idx)].setdefault(stage, int(ns))
drawn = []
for line in open(probe):
    p = line.split()
    if p and p[0] == "processed" and len(p) >= 5:
        drawn.append((int(p[1]), int(p[3]), int(p[4])))  # draw time ms, frame index, received ns

# The recorded window of each processing mode, from the result files of scopeone_live.py
import json, pathlib
tag = sys.argv[3] if len(sys.argv) > 3 else "_path"
names = ["cpp_gauss", "py_gauss", "cpp_freq", "py_freq"]
windows = []
for name in names:
    t0, t1 = json.loads(pathlib.Path(f"data/scopeone_{name}_2048{tag}.json").read_text())["result"]["window_ms"]
    windows.append([d for d in drawn if t0 <= d[0] <= t1])
for name, win in zip(names, windows):
    rows = defaultdict(list)
    for t_ms, idx, recv_ns in win:
        s = stamps.get(idx, {})
        if not all(k in s for k in ("submit", "pstart", "pend", "pflush")):
            continue
        draw_ns = t_ms * 1_000_000
        rows["received -> submit"].append((s["submit"] - recv_ns) / 1e6)
        rows["submit -> start"].append((s["pstart"] - s["submit"]) / 1e6)
        rows["processing"].append((s["pend"] - s["pstart"]) / 1e6)
        rows["end -> main thread"].append((s["pflush"] - s["pend"]) / 1e6)
        rows["main thread -> drawn"].append((draw_ns - s["pflush"]) / 1e6)
        rows["total"].append((draw_ns - recv_ns) / 1e6)
    print(f"{name}: {len(rows['total'])} frames")
    for k, v in rows.items():
        print(f"  {k:22s} {statistics.median(v):7.1f}")

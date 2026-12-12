"""Runs one processing mode of scopeone_live.py several times in one ScopeOne session at one size, to
see whether the live view gets slower each time processing is started and stopped.

    python repeat_window.py MODE SIZE COUNT [keep]     e.g. repeat_window.py cpp_gauss 2048 5
"""
import statistics
import sys
from collections import defaultdict
from pathlib import Path

import lat_common as lc
import scopeone_live as sl
from scopeone import ScopeOne

mode, n, count = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
# keep: start processing once and only repeat the measuring window (which sets the visible layers)
keep = len(sys.argv) > 4 and sys.argv[4] == "keep"
module_id, params, _ = sl.WINDOWS[mode]
s = ScopeOne()
s.load_config(lc.CONFIG)
for f in sl.MODULE_FILES:
    try:
        s.remove_python_script(f)
    except RuntimeError:
        pass
    s.add_python_script(f)
s.stop_processing()
s.stop_preview("All")
for p, v in lc.CAMERA_PROPERTIES + [("Exposure", str(lc.EXPOSURE_MS))]:
    s.set_property(lc.CAMERA, p, v)
o = (lc.FULL - n) // 2
s.set_roi(lc.CAMERA, o, o, n, n)
sl.clear(s)
s.start_preview(lc.CAMERA)


def stages(t0, t1):
    """Median ms between the stages of the processed frames drawn between t0 and t1 (ms)"""
    stamps = defaultdict(dict)
    for line in Path("data/path.txt").read_text().splitlines():
        stage, ns, idx = line.split()
        stamps[int(idx)].setdefault(stage, int(ns))
    rows = defaultdict(list)
    for line in sl.PROBE.read_text(errors="replace").splitlines():
        q = line.split()
        if len(q) < 5 or q[0] != "processed" or not t0 <= int(q[1]) <= t1:
            continue
        st = stamps.get(int(q[3]), {})
        if all(k in st for k in ("submit", "pstart", "pend", "pflush")):
            rows["recv>submit"].append((st["submit"] - int(q[4])) / 1e6)
            rows["process"].append((st["pend"] - st["pstart"]) / 1e6)
            rows["end>main"].append((st["pflush"] - st["pend"]) / 1e6)
            rows["main>drawn"].append((int(q[1]) * 1e6 - st["pflush"]) / 1e6)
    return "  ".join(f"{k} {statistics.median(v):.1f}" for k, v in rows.items())


for i in range(count):
    if not keep or i == 0:
        s.add_processing_module(module_id, params)
        s.start_processing(lc.CAMERA)
    t0, t1, _ = sl.window(s, f"proc:{lc.CAMERA}")
    lat, rates = sl.read_probe("processed", f"proc:{lc.CAMERA}", t0, t1)
    print(f"{mode} {n} run {i + 1}: shown {len(lat) / ((t1 - t0) / 1000):.1f} fps, "
          f"latency median {statistics.median(lat):.1f} ms | {stages(t0, t1)}", flush=True)
    if not keep:
        sl.clear(s)
s.stop_preview("All")

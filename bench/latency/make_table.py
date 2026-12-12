"""HTML table of the repeated runs (tags _r1.._r3): every way, every condition.
Median of the per-run medians; 5-95 % and frames shown per second from the run with that median.

    python make_table.py > data/latency_table_repeats.html
"""
import json
import sys

sys.stdout.reconfigure(encoding="utf-8")
import pathlib

HERE = pathlib.Path(__file__).resolve().parent
DATA = HERE / "data" if (HERE / "data").is_dir() else HERE.parent / "data"
TAGS = ("_r1", "_r2", "_r3")
MODES = {"raw": "原始帧", "gauss": "高斯模糊", "freq": "频域滤波"}


def load(name):
    runs = sorted((json.loads((DATA / f"{name}{t}.json").read_text())["result"] for t in TAGS
                   if (DATA / f"{name}{t}.json").exists()), key=lambda r: r["latency_median"])
    return runs or None


print('<div class="scroll"><table><thead><tr><th>处理</th><th class="n">大小</th><th>程序</th>'
      '<th class="n">延迟中位数 ms</th><th class="n">3 次的中位数 ms</th><th class="n">5–95% ms</th>'
      '<th class="n">每秒画出</th></tr></thead><tbody>')
for mode, label in MODES.items():
    for n in (512, 1024, 2048):
        napari = {v: load(f"napari_{v}_{mode}_{n}") for v in ("gui", "thread", "pipe")}
        best = min(napari, key=lambda v: napari[v][1]["latency_median"])
        rows = [(f"napari {v}" + (" <b>（最好）</b>" if v == best else ""), napari[v]) for v in napari]
        if mode == "raw":
            rows.append(("ScopeOne", load(f"scopeone_raw_{n}")))
        else:
            rows += [("ScopeOne + Python", load(f"scopeone_py_{mode}_{n}")),
                     ("ScopeOne C++", load(f"scopeone_cpp_{mode}_{n}"))]
        for name, runs in rows:
            mid = runs[1]
            each = " / ".join(f"{r['latency_median']:.1f}" for r in runs)
            print(f'<tr><td>{label}</td><td class="n">{n}²</td><td>{name}</td>'
                  f'<td class="n">{mid["latency_median"]:.1f}</td><td class="n">{each}</td>'
                  f'<td class="n">{mid["latency_p5"]:.1f}–{mid["latency_p95"]:.1f}</td>'
                  f'<td class="n">{mid["shown_fps"]:.1f}</td></tr>')
print("</tbody></table></div>")

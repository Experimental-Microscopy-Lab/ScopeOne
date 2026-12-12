"""Display latency: ScopeOne C++, ScopeOne + Python, the best of the three napari ways (napari-micromanager
is kept in latency_summary.json, not drawn).

Reads data/*.json, writes data/latency_summary.json (every run) and figures/latency_display.png one folder up.
The data folder is beside the script (bench folder) or beside its folder (record page: latency/code, latency/data).
Bars: median of 3 runs (dots: each run's median); whiskers: 5th-95th percentile of the middle run; number: median ms.
"""
import json
import pathlib

import matplotlib.pyplot as plt
import numpy as np

HERE = pathlib.Path(__file__).resolve().parent
DATA = HERE / "data" if (HERE / "data").is_dir() else HERE.parent / "data"
OUT = DATA.parent.parent / "figures"
SIZES = (512, 1024, 2048)
MODES = {"raw": "Raw", "gauss": "Gaussian blur (σ = 2)", "freq": "Frequency filter (2–10 px)"}
COLORS = {"plugin": "#9aa3ad", "napari": "#1baf7a", "py": "#eb6834", "cpp": "#2a78d6"}
LABELS = {"plugin": "napari-micromanager", "napari": "Python, napari (best of 3)",
          "py": "ScopeOne + Python", "cpp": "ScopeOne C++"}
INK, MUTED, GRID = "#0b0b0b", "#52514e", "#e4e3df"


REPEATS = ("_r1", "_r2", "_r3")


def load(name, tags=REPEATS):
    """Median of the per-run medians; the whiskers and shown fps come from the run with that median."""
    runs = [json.loads((DATA / f"{name}{t}.json").read_text())["result"]
            for t in tags if (DATA / f"{name}{t}.json").exists()]
    if not runs:
        return None
    runs.sort(key=lambda r: r["latency_median"])
    mid = dict(runs[len(runs) // 2])
    mid["run_medians"] = [r["latency_median"] for r in runs]
    return mid


rows = {}
for n in SIZES:
    for mode in MODES:
        napari = {v: load(f"napari_{v}_{mode}_{n}") for v in ("gui", "thread", "pipe")}
        best = min((v for v in napari if napari[v]), key=lambda v: napari[v]["latency_median"])
        so = {"raw": ("raw", None), "gauss": ("py_gauss", "cpp_gauss"), "freq": ("py_freq", "cpp_freq")}[mode]
        rows[(mode, n)] = {
            "plugin": load(f"napari_mm_plugin_raw_{n}", ("",)) if mode == "raw" else None,
            "napari": napari[best], "napari_variant": best, "napari_all": napari,
            "py": load(f"scopeone_{so[0]}_{n}") if mode != "raw" else None,
            "cpp": load(f"scopeone_{so[1] or so[0]}_{n}"),
        }
(DATA / "latency_summary.json").write_text(json.dumps(
    {f"{m}_{n}": r for (m, n), r in rows.items()}, indent=1))

plt.rcParams.update({"font.family": "Arial", "font.size": 10, "axes.edgecolor": MUTED,
                     "xtick.color": MUTED, "ytick.color": MUTED})
fig, axes = plt.subplots(1, 3, figsize=(13, 4.6))
for ax, (mode, title) in zip(axes, MODES.items()):
    # The order of the earlier figures: ScopeOne C++, ScopeOne + Python, Python (napari)
    keys = ["cpp", "napari"] if mode == "raw" else ["cpp", "py", "napari"]
    width = 0.8 / len(keys)
    gap = 0.015 * max(rows[(mode, n)][k]["latency_p95"] for k in keys for n in SIZES)
    for i, key in enumerate(keys):
        for j, n in enumerate(SIZES):
            r = rows[(mode, n)][key]
            x = j + (i - (len(keys) - 1) / 2) * width
            med = r["latency_median"]
            ax.bar(x, med, width * 0.92, color=COLORS[key], label=LABELS[key] if j == 0 else None)
            ax.errorbar(x, med, yerr=[[med - r["latency_p5"]], [r["latency_p95"] - med]], color=INK,
                        capsize=2, lw=0.8)
            ax.scatter([x] * len(r["run_medians"]), r["run_medians"], s=6, color="white", edgecolors=INK,
                       linewidths=0.6, zorder=3)
            ax.text(x, max(r["latency_p95"], *r["run_medians"]) + gap, f"{med:.1f}" if med < 10 else f"{med:.0f}", ha="center", va="bottom", fontsize=7.5, color=INK)
    ax.set_xticks(range(len(SIZES)), [f"{n}²" for n in SIZES])
    ax.set_title(title, loc="left", fontsize=11)
    ax.set_xlabel("Image size (px)")
    ax.grid(axis="y", color=GRID, lw=0.8)
    ax.set_axisbelow(True)
    for side in ("top", "right"):
        ax.spines[side].set_visible(False)
axes[0].set_ylabel("Camera → screen latency (ms)")
handles = {}
for ax in axes[::-1]:
    for h, l in zip(*ax.get_legend_handles_labels()):
        handles.setdefault(l, h)
fig.legend(handles.values(), handles.keys(), loc="upper center", ncol=4, frameon=False, fontsize=10)
fig.text(0.01, 0.01, "Bars: median of 3 runs (dots: each run's median); whiskers: 5th–95th percentile of the middle run. "
         "Both windows maximized; ScopeOne's image area was about 2100 px wide, napari's about 3200 px.",
         fontsize=8, color=MUTED)
fig.tight_layout(rect=(0, 0.04, 1, 0.92))
OUT.mkdir(exist_ok=True)
fig.savefig(OUT / "latency_display.png", dpi=170)
print(OUT / "latency_display.png")
for (mode, n), r in rows.items():
    print(mode, n, "napari best:", r["napari_variant"],
          {k: (round(r[k]["latency_median"], 1), round(r[k]["shown_fps"], 1)) for k in ("plugin", "napari", "py", "cpp") if r[k]})

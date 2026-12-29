# Display latency bench

Camera-to-screen latency of the live view: ScopeOne with a C++ module, ScopeOne with a Python module,
and the same Python functions in napari (three ways: `gui`, `thread`, `pipe`). The time runs from
Micro-Manager receiving a frame (`TimeReceivedByCore`) to the end of the first draw that shows it.

Camera: DemoCamera from `config/MMConfig_demo.cfg`, 2048 x 2048 sensor, 16 bit, Fluorescent Beads,
FastImage 0, exposure 2 ms, centred ROI of 512, 1024 or 2048. Processing: Gaussian blur (sigma 2) and
the frequency filter of `ScopeOneCore/python/scopeone/examples/processing_frequency_filter.py`
(2-10 px, smooth). All settings are in `lat_common.py`.

## Needs

- This branch built with `scripts/build.ps1 --target core`, then `--target gui`. The probes in the
  source only run when their environment variables are set (`SCOPEONE_LATENCY_FILE`,
  `SCOPEONE_PATH_FILE`, `SCOPEONE_STAGE_FILE`, `SCOPEONE_MM_BUFFER_MB`); the launcher sets them.
- vsync off for every program. ScopeOne turns it off in `src/main.cpp` on this branch, the napari
  scripts in `lat_common.napari_without_vsync`. `python check_vsync.py` checks napari (draws per
  second above the refresh rate) and `python check_vsync.py on` shows the rate with vsync.
  The graphics driver must not force vsync on.
- Micro-Manager 2.0 for the Python side (its device adapters), at `C:\Program Files\Micro-Manager-2.0`
  or in `MM_PATH`.
- A Python with napari, napari-micromanager, pymmcore-plus, opencv-python-headless, numpy, scipy and
  matplotlib, in `BENCH_PYTHON` or first on the PATH. The versions used are written into every result.

## Run

```powershell
$env:BENCH_PYTHON = "<path to python.exe>"
.\run_repeats.ps1              # 3 repeats of everything, about 1.5 h
.\run_scopeone_repeats.ps1     # ScopeOne only, about 30 min
python plot_latency.py         # ..\figures\latency_display.png and data\latency_summary.json
python make_table.py > data\latency_table_repeats.html
python path_stages.py data\path.txt data\probe.txt _r3   # stages of the last ScopeOne run (2048)
```

Results go to `data\` (one JSON per run, with every frame's latency, tags `_r1`, `_r2`, ...). Both
programs run maximized; the launcher checks ScopeOne's window and stops if it is not maximized.
Leave the screen alone while it runs.

Other settings: `BENCH_EXPOSURE`, `BENCH_WARMUP` (s, default 15), `BENCH_RECORD` (s, default 20),
`BENCH_TAG`, `BENCH_FAST=1` (FastImage 1, all-zero frames), `BENCH_REMOVE_SCRIPTS` (other copies of
the module scripts that ScopeOne still remembers, joined by `;`).

`repeat_window.py MODE SIZE COUNT` starts and stops one kind of processing many times in one ScopeOne
session; it showed the live view getting slower over a long session, so the repeats start ScopeOne
again for each size. `napari_mm_plugin.py` times the live view of the napari-micromanager plugin.

The size of the image area changes the draw time on a 4K display: on the test machine ScopeOne's
preview drew at about 100 frames per second with its side panels hidden and about 255 with them shown.

In `latency_display.png` the bars are the median of 3 runs, the dots each run's median, and the whiskers
the 5th-95th percentile of the middle run. Both windows were maximized; ScopeOne's image area was about
2100 px wide and napari's about 3200 px.

"""ScopeOne live view: raw, built-in C++ modules and Python modules, through the Local API.

    python scopeone_live.py N [N ...]

ScopeOne must be started with start_scopeone_latency.ps1 (bench build, latency probe in data\\probe.txt,
frames stamped with TimeReceivedByCore). Per size, each window: warm-up, then the probe lines of the
recorded seconds.
- raw:        the camera layer
- cpp_gauss:  gaussian_blur, kernel 17, sigma 2 (as cv2.GaussianBlur(img, (0, 0), 2))
- py_gauss:   gauss_module.py, cv2.GaussianBlur(img, (0, 0), 2)
- cpp_freq:   frequency_domain_filter with pocketfft, 2-10 px, smooth
- py_freq:    bench_frequency_filter.py, ScopeOne's example frequency_filter, 2-10 px, smooth
"""
import os
import pathlib
import json
import statistics
import sys
import time

from scopeone import ScopeOne

import lat_common as lc

PROBE = lc.DATA / "probe.txt"
MODULE_FILES = [str(lc.HERE / "gauss_module.py"), str(lc.HERE / "bench_frequency_filter.py")]
WINDOWS = {
    "cpp_gauss": ("gaussian_blur", {"kernel_size": 17, "sigma": lc.SIGMA}, None),
    "py_gauss": ("test.gauss", {"sigma": lc.SIGMA}, "blur_ms"),
    "cpp_freq": ("frequency_domain_filter", {"output_mode": 2, "min_feature_size": 2.0, "max_feature_size": 10.0,
                                             "filter_kind": 0, "fft": 1}, None),
    "py_freq": ("bench.frequency_filter", {"min_feature_size": 2.0, "max_feature_size": 10.0, "filter_kind": 0},
                "filter_ms"),
}


def read_probe(kind, layer, t0, t1):
    time.sleep(1.5)  # the probe flushes once a second
    lat, rates = [], []
    for line in PROBE.read_text(encoding="utf-8", errors="replace").splitlines():
        parts = line.split()
        if not parts:
            continue
        if parts[0] == "rate":
            if parts[2] == layer and t0 <= int(parts[1]) <= t1:
                rates.append(float(parts[3]))
        elif parts[0] == kind and t0 <= int(parts[1]) <= t1:
            lat.append(float(parts[2]))
    return lat, rates


def clear(s):
    s.stop_processing()
    for m in reversed(s.processing_modules()):
        s.remove_processing_module(m["index"])


def window(s, layer, measure_name=None):
    s.set_visible_layers([layer])
    time.sleep(lc.WARMUP_S)
    while measure_name and s.wait_event(["measurement"], timeout=0) is not None:
        pass
    measured = []
    t0 = int(time.time() * 1000)
    end = time.time() + lc.RECORD_S
    while time.time() < end:
        if not measure_name:
            time.sleep(end - time.time())
            break
        e = s.wait_event(["measurement"], timeout=max(0.0, end - time.time()))
        if e:
            for m in e.get("data", e).get("measurements", []):
                if m.get("name") == measure_name:
                    measured.append(float(m["value"]))
    return t0, int(time.time() * 1000), measured


def main():
    sizes = [int(a) for a in sys.argv[1:]] or [512, 1024, 2048]
    # The window size the launcher found, which must be maximized like the napari windows
    window_state = json.loads((lc.DATA / "scopeone_window.json").read_text(encoding="utf-8-sig"))
    s = ScopeOne()
    s.load_config(lc.CONFIG)
    # ScopeOne keeps the scripts added before. Another copy of a module script registers the same module
    # ids, so BENCH_REMOVE_SCRIPTS (paths joined by ;) names copies to remove first.
    old = [f for f in os.environ.get("BENCH_REMOVE_SCRIPTS", "").split(os.pathsep) if f]
    for f in MODULE_FILES + old:
        try:
            s.remove_python_script(f)
        except RuntimeError:
            pass
    for f in MODULE_FILES:
        s.add_python_script(f)
    for n in sizes:
        s.stop_processing()
        s.stop_preview("All")
        for p, v in lc.CAMERA_PROPERTIES + [("Exposure", str(lc.EXPOSURE_MS))]:
            s.set_property(lc.CAMERA, p, v)
        o = (lc.FULL - n) // 2
        s.set_roi(lc.CAMERA, o, o, n, n)
        clear(s)
        s.start_preview(lc.CAMERA)

        t0, t1, _ = window(s, f"raw:{lc.CAMERA}")
        lat, rates = read_probe("raw", f"raw:{lc.CAMERA}", t0, t1)
        results = {"raw": lc.summary(lat, {"processed_fps": None, "window_ms": [t0, t1]}) | {"latency": lat}}

        for name, (module_id, params, measure_name) in WINDOWS.items():
            s.add_processing_module(module_id, params)
            if measure_name:
                s.subscribe(["measurement"])
            s.start_processing(lc.CAMERA)
            t0, t1, measured = window(s, f"proc:{lc.CAMERA}", measure_name)
            if measure_name:
                s.unsubscribe(["measurement"])
            lat, rates = read_probe("processed", f"proc:{lc.CAMERA}", t0, t1)
            results[name] = lc.summary(lat, {
                "processed_fps": statistics.mean(rates) if rates else None,
                "filter_ms_median": statistics.median(measured) if measured else None,
                "window_ms": [t0, t1]}) | {"latency": lat}
            clear(s)
        s.stop_preview("All")

        for name, r in results.items():
            lat = r.pop("latency")
            path = lc.write(f"scopeone_{name}_{n}", {"group": "scopeone", "mode": name, "size": n,
                                                    "result": r, "latency": lat, "window": window_state})
            print(f"scopeone {name} {n}: shown {r['shown_fps']:.1f} fps, processed {r['processed_fps'] or 0:.1f} fps, "
                  f"latency median {r['latency_median'] or 0:.1f} ms ({r['latency_p5']:.1f}-{r['latency_p95']:.1f}), "
                  f"filter {r.get('filter_ms_median') or 0:.1f} ms -> {path.name}", flush=True)
    for f in MODULE_FILES:
        s.remove_python_script(f)
    s.clear_roi(lc.CAMERA)


if __name__ == "__main__":
    main()

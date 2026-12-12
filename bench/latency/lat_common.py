"""Shared settings of the display latency benches.

Camera: DemoCamera, 2048 x 2048 sensor, 16 bit, Fluorescent Beads, FastImage 0, centred ROI of n x n.
Latency of a frame: from Micro-Manager receiving it (TimeReceivedByCore) to the end of the draw that
first shows it (glFinish in a draw callback placed last). ScopeOne's bench build stamps its frames with
the same TimeReceivedByCore when SCOPEONE_LATENCY_FILE is set.
"""
import json
import os
import pathlib
import platform
import statistics
import sys
import time
from datetime import datetime

HERE = pathlib.Path(__file__).resolve().parent
DATA = HERE / "data"
REPO = HERE.parents[1]
EXAMPLES = REPO / "ScopeOneCore" / "python" / "scopeone" / "examples"
# Micro-Manager install for the Python benches (its device adapters); MM_PATH overrides it
MM_PATH = os.environ.get("MM_PATH", r"C:\Program Files\Micro-Manager-2.0")
CONFIG = str(REPO / "config" / "MMConfig_demo.cfg")
CAMERA = "Camera"
FULL = 2048
EXPOSURE_MS = float(os.environ.get("BENCH_EXPOSURE", "2"))
WARMUP_S = float(os.environ.get("BENCH_WARMUP", "15"))
RECORD_S = float(os.environ.get("BENCH_RECORD", "20"))
MAXIMIZE = os.environ.get("BENCH_MAXIMIZE", "1") == "1"
SIGMA = 2.0
FREQ = {"min_feature_size": 2.0, "max_feature_size": 10.0, "filter_kind": 0}
CAMERA_PROPERTIES = [("OnCameraCCDXSize", str(FULL)), ("OnCameraCCDYSize", str(FULL)), ("PixelType", "16bit"),
                     ("BitDepth", "16"), ("FastImage", "0"), ("Mode", "Fluorescent Beads")]
# BENCH_FAST=1: the old condition, FastImage 1 (all-zero frames)
if os.environ.get("BENCH_FAST") == "1":
    CAMERA_PROPERTIES = [p for p in CAMERA_PROPERTIES if p[0] != "FastImage"] + [("FastImage", "1")]


def setup_core(core, n):
    core.loadSystemConfiguration(CONFIG)
    for prop, value in CAMERA_PROPERTIES:
        core.setProperty(CAMERA, prop, value)
    o = (FULL - n) // 2
    core.setROI(o, o, n, n)
    core.setExposure(EXPOSURE_MS)


def received_s(md):
    """TimeReceivedByCore in seconds since the epoch (it is local time with microseconds)."""
    return datetime.strptime(md["TimeReceivedByCore"].strip(), "%Y-%m-%d %H:%M:%S.%f").timestamp()


def make_filter(mode):
    """The function a frame goes through: raw (none), gauss (OpenCV) or freq (ScopeOne's example)."""
    if mode == "raw":
        return None
    if mode == "gauss":
        import cv2
        return lambda img: cv2.GaussianBlur(img, (0, 0), SIGMA)
    sys.path.insert(0, str(EXAMPLES))
    from processing_frequency_filter import frequency_filter
    return lambda img: frequency_filter(img, FREQ["min_feature_size"], FREQ["max_feature_size"],
                                        FREQ["filter_kind"], 16)


def napari_without_vsync():
    """napari draws without waiting for vsync, as the ScopeOne bench build does."""
    import napari._vispy.canvas as napari_canvas
    from qtpy.QtGui import QSurfaceFormat
    init = napari_canvas.NapariSceneCanvas.__init__

    def init_without_vsync(self, *a, **k):
        k["vsync"] = False
        init(self, *a, **k)

    napari_canvas.NapariSceneCanvas.__init__ = init_without_vsync
    fmt = QSurfaceFormat.defaultFormat()
    fmt.setSwapInterval(0)
    QSurfaceFormat.setDefaultFormat(fmt)


def summary(lat, extra=None):
    q = statistics.quantiles(lat, n=20) if len(lat) > 1 else [float("nan")] * 19
    out = {"frames": len(lat), "shown_fps": len(lat) / RECORD_S,
           "latency_median": statistics.median(lat) if lat else None, "latency_p5": q[0], "latency_p95": q[-1]}
    out.update(extra or {})
    return out


def versions():
    import importlib.metadata as md
    out = {"python": platform.python_version(), "platform": platform.platform()}
    for p in ("napari", "vispy", "napari-micromanager", "pymmcore", "pymmcore-plus", "numpy", "scipy",
              "opencv-python-headless", "PyQt6", "scopeone"):
        try:
            out[p] = md.version(p)
        except md.PackageNotFoundError:
            pass
    return out


def write(name, result):
    DATA.mkdir(exist_ok=True)
    path = DATA / f"{name}{os.environ.get('BENCH_TAG', '')}.json"
    result.update({"exposure_ms": EXPOSURE_MS, "warmup_s": WARMUP_S, "record_s": RECORD_S,
                   "versions": versions(), "written": time.strftime("%Y-%m-%d %H:%M:%S")})
    path.write_text(json.dumps(result))
    return path

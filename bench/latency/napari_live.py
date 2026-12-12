"""Pure Python live view in napari, written as well as we can with public APIs.

    python napari_live.py N MODE VARIANT
    MODE: raw | gauss | freq      VARIANT: gui | thread | pipe

gui:    one QTimer on the GUI thread: when the last frame has been drawn, take the newest frame
        (getLastImageAndMD), filter it and give it to the layer. The usual way.
thread: a worker thread takes the newest frame as soon as it has finished the last one and filters it;
        the GUI thread gives the newest result to the layer whenever the last one has been drawn. The
        structure of ScopeOne's live processing.
pipe:   as thread, but the worker takes the next frame only once the GUI has taken its last result, so
        filtering the next frame overlaps drawing this one and no frame is filtered for nothing.
All: vsync off, fixed contrast limits, maximized window (BENCH_MAXIMIZE=0: napari's default size), frames dropped rather than queued.
"""
import sys
import threading
import time

import napari
import numpy as np
from pymmcore_plus import CMMCorePlus
from qtpy.QtCore import QObject, QTimer, Signal
from vispy.gloo import gl

import lat_common as lc


class Bridge(QObject):
    ready = Signal()


def main():
    n, mode, variant = int(sys.argv[1]), sys.argv[2], sys.argv[3]
    lc.napari_without_vsync()
    core = CMMCorePlus(mm_path=lc.MM_PATH)
    lc.setup_core(core, n)
    filt = lc.make_filter(mode)

    viewer = napari.Viewer(title=f"napari {variant} {mode} {n}")
    layer = viewer.add_image(np.zeros((n, n), np.uint16), contrast_limits=(0, 65535), name="live")
    if lc.MAXIMIZE:
        viewer.window._qt_window.showMaximized()
    canvas = viewer.window._qt_viewer.canvas._scene_canvas

    lat, filter_ms, wait_ms = [], [], []
    state = {"pending": None, "recording": False, "done": False, "processed": 0, "latest": None,
             "last_number": None}
    lock = threading.Lock()
    taken = threading.Event()
    taken.set()
    t_start = time.perf_counter()

    def take():
        """The newest frame if it is new: (image, t_recv, t_take), else None."""
        if core.getRemainingImageCount() == 0:
            return None
        try:
            img, md = core.getLastImageAndMD()
        except (RuntimeError, IndexError):  # another thread emptied the buffer in between
            return None
        number = md.get("ImageNumber")
        if number == state["last_number"]:
            return None
        state["last_number"] = number
        return img, lc.received_s(md), time.time()

    def process(frame):
        img, t_recv, t_take = frame
        t0 = time.perf_counter()
        if filt is not None:
            img = filt(img)
        return {"img": img, "t_recv": t_recv, "t_take": t_take, "filter_ms": 1000 * (time.perf_counter() - t0)}

    def show(result):
        layer.data = result["img"]
        state["pending"] = result

    def on_draw(event):
        p = state["pending"]
        if p is None:
            return
        gl.glFinish()
        t_end = time.time()
        state["pending"] = None
        if state["recording"]:
            lat.append(1000 * (t_end - p["t_recv"]))
            filter_ms.append(p["filter_ms"])
            wait_ms.append(1000 * (p["t_take"] - p["t_recv"]))
        if variant != "gui":
            QTimer.singleShot(0, show_latest)

    canvas.events.draw.connect(on_draw, position="last")

    def finish():
        state["done"] = True
        timer.stop()
        core.stopSequenceAcquisition()
        viewer.close()

    def tick():
        elapsed = time.perf_counter() - t_start
        state["recording"] = elapsed >= lc.WARMUP_S
        if elapsed >= lc.WARMUP_S + lc.RECORD_S:
            finish()
            return
        if variant == "gui" and state["pending"] is None:
            frame = take()
            if frame is not None:
                if state["recording"]:
                    state["processed"] += 1
                show(process(frame))

    bridge = Bridge()

    def show_latest():
        if state["pending"] is not None:
            return
        with lock:
            result, state["latest"] = state["latest"], None
        if result is not None:
            taken.set()
            show(result)

    bridge.ready.connect(show_latest)

    def worker():
        while not state["done"]:
            if variant == "pipe" and not taken.wait(0.1):
                continue
            frame = take()
            if frame is None:
                time.sleep(0.0005)
                continue
            result = process(frame)
            if state["recording"]:
                state["processed"] += 1
            with lock:
                state["latest"] = result
            if variant == "pipe":
                taken.clear()
            bridge.ready.emit()

    timer = QTimer()
    timer.setInterval(0 if variant == "gui" else 100)
    timer.timeout.connect(tick)
    core.startContinuousSequenceAcquisition(0)
    timer.start()
    # The window size while recording, in device pixels, to check that the window was maximized
    win = viewer.window._qt_window
    QTimer.singleShot(int(lc.WARMUP_S * 1000), lambda: state.__setitem__("window", {
        "maximized": win.isMaximized(), "width_px": round(win.width() * win.devicePixelRatioF()),
        "height_px": round(win.height() * win.devicePixelRatioF())}))
    if variant != "gui":
        threading.Thread(target=worker, daemon=True).start()
    napari.run()

    import statistics
    out = {"group": f"napari_{variant}", "mode": mode, "size": n,
           "result": lc.summary(lat, {"processed_fps": state["processed"] / lc.RECORD_S,
                                      "filter_ms_median": statistics.median(filter_ms) if filter_ms else None,
                                      "wait_in_mm_ms_median": statistics.median(wait_ms) if wait_ms else None}),
           "latency": lat, "window": state.get("window")}
    path = lc.write(f"napari_{variant}_{mode}_{n}", out)
    r = out["result"]
    print(f"napari {variant} {mode} {n}: shown {r['shown_fps']:.1f} fps, processed {r['processed_fps']:.1f} fps, "
          f"latency median {r['latency_median']:.1f} ms ({r['latency_p5']:.1f}-{r['latency_p95']:.1f}), "
          f"filter {r['filter_ms_median'] or 0:.1f} ms -> {path.name}", flush=True)


if __name__ == "__main__":
    main()

"""Live view of the napari-micromanager plugin, as a user runs it (raw frames only: it has no processing).

    python napari_mm_plugin.py N

The plugin's own live mode: startContinuousSequenceAcquisition, then its timer (one per exposure) puts
getLastImage() into the "preview" layer. Measured without changing what it does: getLastImage is
wrapped to also read the frame's TimeReceivedByCore, and a draw callback placed last times the draw.
vsync off and a maximized window, as in the other benches.
"""
import sys
import time

import napari
from qtpy.QtCore import QTimer
from vispy.gloo import gl

import lat_common as lc


def main():
    n = int(sys.argv[1])
    lc.napari_without_vsync()
    from napari_micromanager.main_window import MainWindow

    viewer = napari.Viewer(title=f"napari-micromanager {n}")
    window = MainWindow(viewer)
    viewer.window.add_dock_widget(window, name="micromanager")
    if lc.MAXIMIZE:
        viewer.window._qt_window.showMaximized()
    core = window.core
    lc.setup_core(core, n)
    canvas = viewer.window._qt_viewer.canvas._scene_canvas

    state = {"taken": None, "pending": None, "recording": False, "shown_numbers": set()}
    lat, wait_ms = [], []
    get_last_image = core.getLastImageAndMD

    def get_last_image_timed(*args, **kwargs):
        img, md = get_last_image()
        state["taken"] = {"t_recv": lc.received_s(md), "t_take": time.time(), "number": md.get("ImageNumber")}
        return img

    core.getLastImage = get_last_image_timed

    def on_draw(event):
        p = state["taken"]
        if p is None or p["number"] in state["shown_numbers"]:
            return
        gl.glFinish()
        t_end = time.time()
        state["shown_numbers"].add(p["number"])
        if state["recording"]:
            lat.append(1000 * (t_end - p["t_recv"]))
            wait_ms.append(1000 * (p["t_take"] - p["t_recv"]))

    canvas.events.draw.connect(on_draw, position="last")
    t_start = time.perf_counter()

    def tick():
        elapsed = time.perf_counter() - t_start
        state["recording"] = elapsed >= lc.WARMUP_S
        if elapsed >= lc.WARMUP_S + lc.RECORD_S:
            timer.stop()
            core.stopSequenceAcquisition()
            viewer.close()

    timer = QTimer()
    timer.setInterval(100)
    timer.timeout.connect(tick)
    QTimer.singleShot(500, core.startContinuousSequenceAcquisition)
    timer.start()
    napari.run()

    import statistics
    out = {"group": "napari_mm_plugin", "mode": "raw", "size": n,
           "result": lc.summary(lat, {"wait_in_mm_ms_median": statistics.median(wait_ms) if wait_ms else None}),
           "latency": lat}
    path = lc.write(f"napari_mm_plugin_raw_{n}", out)
    r = out["result"]
    print(f"napari-micromanager raw {n}: shown {r['shown_fps']:.1f} fps, latency median "
          f"{r['latency_median']:.1f} ms ({r['latency_p5']:.1f}-{r['latency_p95']:.1f}) -> {path.name}", flush=True)


if __name__ == "__main__":
    main()

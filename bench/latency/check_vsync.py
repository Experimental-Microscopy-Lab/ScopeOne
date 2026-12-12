"""Is napari's drawing tied to the 59 Hz refresh? Redraw a tiny image as fast as possible for 3 s and
count the draws (canvas.update only, no new data). Above 59 per second means vsync is off. python check_vsync.py [on|off]"""
import sys
import time

import lat_common as lc

if sys.argv[1:] != ["on"]:
    lc.napari_without_vsync()
import napari
import numpy as np
from qtpy.QtCore import QTimer
from vispy.gloo import gl

viewer = napari.Viewer()
layer = viewer.add_image(np.zeros((16, 16), np.uint16), contrast_limits=(0, 65535))
viewer.window._qt_window.showMaximized()
canvas = viewer.window._qt_viewer.canvas._scene_canvas
draws = []
frames = [np.full((16, 16), v, np.uint16) for v in (0, 30000)]


def on_draw(event):
    gl.glFinish()
    draws.append(time.perf_counter())
    QTimer.singleShot(0, canvas.update)


canvas.events.draw.connect(on_draw, position="last")


def report():
    t = [d for d in draws if d > draws[-1] - 3]
    print(f"vsync {sys.argv[1:] or ['off']}: {len(t) / (t[-1] - t[0]):.0f} draws per second", flush=True)
    viewer.close()


QTimer.singleShot(1000, lambda: setattr(layer, "data", frames[1]))
QTimer.singleShot(5000, report)
napari.run()

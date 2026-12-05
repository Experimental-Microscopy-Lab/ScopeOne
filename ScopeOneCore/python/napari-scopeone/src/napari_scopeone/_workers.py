"""Loops that run beside the napari window. A ScopeOne connection answers one request at a time,
so each loop opens a connection of its own."""

import time

from napari.qt.threading import thread_worker
from scopeone import ScopeOne


@thread_worker
def live_frames(camera: str, interval_s: float = 1 / 30):
    """The newest frame of camera whenever its index changes, else None, so the worker can stop."""
    scope = ScopeOne()
    last_index = None
    try:
        while True:
            try:
                frame = scope.latest_raw_frame(camera)
            except RuntimeError:
                # No frame yet right after the preview started
                frame = None
            if frame is not None and frame.frame_index != last_index:
                last_index = frame.frame_index
                yield frame
            else:
                yield None
            time.sleep(interval_s)
    finally:
        scope.close()


@thread_worker
def events(names: list[str]):
    """The events of names as they arrive, None in between."""
    scope = ScopeOne()
    scope.subscribe(names)
    try:
        while True:
            yield scope.wait_event(names, timeout=0.2)
    finally:
        scope.close()

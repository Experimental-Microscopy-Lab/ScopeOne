"""The loops that run beside the napari window. A ScopeOne connection answers one request at a time,
so each of them opens its own."""

import threading
import time

from napari.qt.threading import thread_worker
from scopeone import ScopeOne, open_recording
from scopeone.client import RecordingSession

from ._layers import layer_data

_EVENTS = [
    "preview_state", "config_loaded", "config_unloaded", "experiment_state",
    "exposure_changed", "config_group_changed", "image_snapped",
]


@thread_worker
def follow(drawn: threading.Event):
    """Yield what ScopeOne does as (name, data), for as long as napari runs: connected,
    disconnected, the events, and frames, the newest one of each camera that runs. The next frames
    are fetched once the window has set drawn, so a slow one skips frames instead of queueing them."""
    while True:
        try:
            with ScopeOne(timeout_s=0) as scope:
                yield from _follow_connection(scope, drawn)
        except RuntimeError as error:
            yield "disconnected", str(error)
        time.sleep(0.5)


def _follow_connection(scope, drawn):
    scope.subscribe(_EVENTS)
    status = scope.status()
    previews = status["runningPreviews"]
    recorded = []
    newest = {}
    yield "connected", status
    while True:
        event = scope.wait_event(timeout=1 / 30)
        if event is not None:
            name, data = event["event"], event["data"]
            if name == "preview_state":
                previews = data["cameraIds"]
            elif name == "experiment_state":
                recorded = []
                if data["state"] == "Running":
                    recorded = scope.experiment_status(data["experimentId"])["document"]["plan"]["cameraIds"]
            yield name, data
            continue
        frames = []
        for camera in {*previews, *recorded} if drawn.is_set() else ():
            try:
                frame = scope.latest_raw_frame(camera)
                pixel_um = scope.camera_pixel_size(camera)
            except RuntimeError:
                # No frame yet right after the start
                continue
            if frame.timestamp_ns != newest.get(camera):
                newest[camera] = frame.timestamp_ns
                frames.append((frame, pixel_um))
        if frames:
            drawn.clear()
        yield "frames", frames


@thread_worker
def snap(camera: str):
    """Take one frame, which comes back as image_snapped like every other snap."""
    with ScopeOne() as scope:
        scope.snap(camera)


@thread_worker
def recording(experiment_id: str, paths: list[str]):
    """The layers of a recording that ended, from its files or from the memory of ScopeOne."""
    if paths:
        return [layer_data(open_recording(path)) for path in paths]
    with ScopeOne() as scope:
        session = RecordingSession(scope, experiment_id)
        try:
            return [layer_data(session.to_xarray(camera)) for camera in session.camera_ids()]
        except RuntimeError:
            # The script that recorded it has closed it already
            return []

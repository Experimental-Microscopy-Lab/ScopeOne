"""Record diffusing particles with ScopeOne and track them in napari.

Needs ScopeOne running with config/ScopeOne_MM_demo.cfg (or any configuration with the Example
Camera) and trackpy. The recording opens as a time series, and the tracks follow the time slider.
"""

import sys
import tempfile
import time

import napari
import tifffile
import trackpy
from scopeone import ScopeOne

CAMERA = "Example Camera"

scope = ScopeOne()
scope.set_property(CAMERA, "Pattern", "Brownian Particles")
scope.subscribe(["experiment_state"])
document = scope.experiment_document()
document["plan"].update(cameraIds=[CAMERA], framesPerBurst=300, zPositions=[], streamToDisk=True,
                        saveDir=tempfile.mkdtemp(), baseName="brownian", format="OmeTiff")
scope.start_experiment(document)
while (event := scope.wait_event(["experiment_state"]))["data"]["state"] == "Running":
    pass
movie = tifffile.imread(event["data"]["paths"][0])
pixel = scope.camera_pixel_size(CAMERA) or 1.0

trackpy.quiet()
spots = trackpy.batch(movie, diameter=11, minmass=2000)
tracks = trackpy.filter_stubs(trackpy.link(spots, search_range=10, memory=3), 50)

viewer = napari.Viewer(title="ScopeOne + napari")
_, dock = viewer.window.add_plugin_dock_widget("napari-scopeone", "ScopeOne")
dock._camera.setCurrentText(CAMERA)
viewer.add_image(movie, name="particles", scale=(1, pixel, pixel), units=("s", "µm", "µm"),
                 colormap="gray", contrast_limits=(100, 2500), axis_labels=("t", "y", "x"))
viewer.add_tracks(tracks[["particle", "frame", "y", "x"]].to_numpy(), name="tracks",
                  scale=(1, pixel, pixel), units=("s", "µm", "µm"), tail_length=300, tail_width=2,
                  colormap="turbo", blending="translucent")
viewer.dims.set_point(0, len(movie) - 1)
viewer.scale_bar.visible = True
if len(sys.argv) > 1:
    # The docks are laid out only after a few rounds of the event loop
    viewer.window._qt_window.resize(1800, 1000)
    end = time.monotonic() + 1.5
    while time.monotonic() < end:
        napari.qt.get_qapp().processEvents()
    viewer.screenshot(sys.argv[1], canvas_only=False)
else:
    napari.run()

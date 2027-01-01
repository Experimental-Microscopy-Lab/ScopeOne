"""Record diffusing particles with ScopeOne and track them in napari.

Needs ScopeOne running with config/ScopeOne_MM_demo.cfg (or any configuration with the Example
Camera) and trackpy. The recording opens as a time series, and the tracks follow the time slider.
"""

import sys
import tempfile
import time

import napari
import trackpy
from napari_scopeone import show
from scopeone import ScopeOne

CAMERA = "Example Camera"

scope = ScopeOne()
scope.set_property(CAMERA, "Pattern", "Brownian Particles")
document = scope.experiment_document()
document["plan"].update(cameraIds=[CAMERA], framesPerBurst=300, zPositions=[], streamToDisk=True,
                        saveDir=tempfile.mkdtemp(), baseName="brownian", format="OmeTiff")
movie = scope.start_experiment(document).wait().to_xarray()

trackpy.quiet()
# The worker processes of trackpy run this script again where Python does not fork, so it uses one
spots = trackpy.batch(movie.values, diameter=11, minmass=2000, processes=1)
tracks = trackpy.filter_stubs(trackpy.link(spots, search_range=10, memory=3), 50)

viewer = napari.Viewer(title="ScopeOne + napari")
viewer.window.add_plugin_dock_widget("napari-scopeone", "ScopeOne")
show(movie, viewer)
layer = viewer.layers["brownian"]
viewer.add_tracks(tracks[["particle", "frame", "y", "x"]].to_numpy(), name="tracks", scale=layer.scale,
                  units=layer.units, tail_length=300, tail_width=2, colormap="turbo", blending="translucent")
viewer.dims.set_current_step(0, len(movie) - 1)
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

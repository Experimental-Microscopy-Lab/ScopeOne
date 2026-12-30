"""Record a Z series of beads with ScopeOne and look at it in napari's 3D view.

Needs ScopeOne running with config/ScopeOne_microscope_demo.cfg, whose example camera looks through
its own focus drive at beads spread over 40 µm of depth.
"""

import sys
import tempfile
import time

import napari
from napari_scopeone import show
from scopeone import ScopeOne

Z_RANGE_UM, Z_STEP_UM = 24, 0.5
# At this pixel size the spot of a bead in focus is 1 µm wide, as behind a 60x objective
PIXEL_UM = 0.25

scope = ScopeOne()
camera = scope.camera_ids()[0]
scope.set_camera_pixel_size(camera, PIXEL_UM)
# A field about as wide as the beads are deep
scope.set_roi(camera, 156, 156, 200, 200)
focus = scope.read_z_position()
steps = int(Z_RANGE_UM / Z_STEP_UM)
document = scope.experiment_document()
document["plan"].update(
    cameraIds=[camera], framesPerBurst=1, streamToDisk=True, saveDir=tempfile.mkdtemp(),
    baseName="beads", format="OmeTiff",
    zPositions=[focus + index * Z_STEP_UM for index in range(-steps, steps + 1)])
stack = scope.start_experiment(document).wait().to_xarray()
scope.clear_roi(camera)

viewer = napari.Viewer(title="ScopeOne + napari", ndisplay=3)
viewer.window.add_plugin_dock_widget("napari-scopeone", "ScopeOne")
show(stack, viewer)
layer = viewer.layers["beads"]
layer.colormap = "inferno"
layer.contrast_limits = (700, 3600)
layer.bounding_box.visible = True
layer.bounding_box.points = False
layer.bounding_box.line_color = "#808080"
viewer.axes.visible = True
viewer.axes.colored = True
viewer.camera.angles = (20, -30, 70)
viewer.scale_bar.visible = True
if len(sys.argv) > 1:
    # The docks are laid out only after a few rounds of the event loop
    viewer.window._qt_window.resize(1800, 1000)
    end = time.monotonic() + 1.5
    while time.monotonic() < end:
        napari.qt.get_qapp().processEvents()
    viewer.reset_view()
    viewer.camera.angles = (20, -30, 70)
    viewer.camera.zoom *= 0.65
    napari.qt.get_qapp().processEvents()
    viewer.screenshot(sys.argv[1], canvas_only=False)
else:
    napari.run()

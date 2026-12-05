# napari-scopeone

Acquire with ScopeOne from napari. The dock shows the live image of a camera as a napari layer,
takes snaps as layers of their own, sets the exposure and the presets, and records time and Z series
that open as one layer with the axes and the scale of the recording, ready for napari's 3D view and
for segmentation and tracking plugins.

```
pip install -e ScopeOneCore/python/scopeone -e ScopeOneCore/python/napari-scopeone
ScopeOne --headless --config config/ScopeOne_MM_demo.cfg
napari -w napari-scopeone
```

The dock connects to the ScopeOne that is running on the same computer, with or without its window.
In the napari console, `scope` is the `scopeone.ScopeOne` connection of the dock.

`examples/brownian_tracking.py` records diffusing particles and tracks them with trackpy, and
`examples/beads_3d.py` records a Z series with `config/ScopeOne_microscope_demo.cfg` and shows it in
3D. With a file name as argument, each saves a screenshot of the window instead of staying open.

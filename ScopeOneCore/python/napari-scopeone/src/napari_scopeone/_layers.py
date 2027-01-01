"""Between the arrays of the scopeone client and napari layers."""

import napari
import numpy as np

# The client imports xarray when it opens a recording, which happens in a thread here, and napari
# failed when it looked at the half imported module meanwhile
import xarray  # noqa: F401
from scopeone import open_recording
from scopeone.recording import metadata_file


def layer_data(array) -> tuple:
    """The layer data tuple of a scopeone xarray.DataArray, with one layer for each channel."""
    # Every channel is recorded in the first time point and in the middle plane of Z
    middle = {axis: array.sizes[axis] // 2 if axis == "z" else 0 for axis in array.dims[:-2] if axis != "c"}
    planes = np.asarray(array.isel(middle))
    axes = [axis for axis in array.dims if axis != "c"]
    options = {
        "name": array.name,
        "scale": [_step(array, axis) for axis in axes],
        "units": [array[axis].attrs.get("units", "pixel") for axis in axes],
        "axis_labels": axes,
        "metadata": dict(array.attrs),
        "multiscale": False,
    }
    if "c" in array.dims:
        options["channel_axis"] = array.dims.index("c")
        options["name"] = [f"{array.name} {channel}" for channel in array["c"].values]
        options["contrast_limits"] = [contrast(plane) for plane in planes]
        if "color" in array.coords:
            options["colormap"] = list(array["color"].values)
    else:
        options["contrast_limits"] = contrast(planes)
    return array.data, options, "image"


# The spacing of an axis, the mean one for the measured times
def _step(array, axis: str) -> float:
    if axis not in array.coords or array.sizes[axis] == 1 or array[axis].dtype.kind != "f":
        return 1.0
    values = array[axis].values
    return abs(float(values[-1] - values[0])) / (len(values) - 1) or 1.0


def contrast(image) -> tuple[float, float]:
    low, high = np.percentile(image, (0.1, 99.9))
    return low, max(high, low + 1)


def show(array, viewer=None):
    """Add what RecordingSession.to_xarray or open_recording returned to viewer, by default the
    current one or a new one. Returns the viewer."""
    viewer = viewer or napari.current_viewer() or napari.Viewer()
    data, options, _ = layer_data(array)
    viewer.add_image(data, **options)
    return viewer


def get_reader(path):
    if isinstance(path, str) and metadata_file(path):
        return lambda path: [layer_data(open_recording(path))]

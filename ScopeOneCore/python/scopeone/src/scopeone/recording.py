"""Recordings as xarray arrays: the pixels with the names, coordinates and units of their axes.

Needs the packages of ``pip install "scopeone[xarray]"``.
"""

from __future__ import annotations

import json
from pathlib import Path, PureWindowsPath

import numpy as np


def metadata_file(path) -> Path | None:
    """The _metadata.json that ScopeOne wrote with the recording path belongs to, or None."""
    path = Path(path)
    if path.name.endswith("_metadata.json"):
        return path
    # Several cameras have a folder each, and so have the TIFFs of several positions
    return next((file for folder in path.parents[:3] for file in folder.glob("*_metadata.json")), None)


def open_recording(path, camera: str | None = None):
    """Open a recording on disk as an xarray.DataArray, which reads a frame when it is used.

    path is an OME-TIFF, OME-Zarr or TIFF of the recording, or its _metadata.json. The axes are those
    of p, t, c, z, y and x that the recording has, in seconds, µm, preset names and position labels.
    camera chooses one when path does not.
    """
    path = Path(path)
    record = metadata_file(path)
    if record is None:
        raise FileNotFoundError(f"No ScopeOne _metadata.json belongs to {path}")
    document = json.loads(record.read_text(encoding="utf-8"))
    outputs = document["output"]["files"]
    # The recording may have moved since, maybe to another system, so only the end of a path counts:
    # the name of the file, after the folder of its camera when there are several
    parts = 2 if len(outputs) > 1 else 1
    files = {name: record.parent.joinpath(*PureWindowsPath(output["rawPath"]).parts[-parts:])
             for name, output in outputs.items()}
    if path != record:
        files = {name: file for name, file in files.items() if file in (path, path.parent)}
        if not files:
            raise FileNotFoundError(f"{path} is not part of the recording of {record}")
    camera = one_camera(files, camera)
    planes, pixel_um = _read(files[camera])
    if planes.ndim == 3:
        planes = _arrange(planes, document, camera)
    return _label(planes, document, camera, pixel_um or document["plan"]["pixelSizeUm"],
                  path=str(files[camera]))


def recorded_array(images: list, document: dict, camera: str, pixel_um: float):
    """The images of camera in memory, in the order of the events of document, as open_recording
    gives them from disk."""
    return _label(_arrange(np.stack(images), document, camera), document, camera, pixel_um)


def one_camera(cameras, camera: str | None) -> str:
    if camera is None and len(cameras) == 1:
        return next(iter(cameras))
    if camera not in cameras:
        raise ValueError(f"Choose one camera of the recording: {', '.join(cameras)}")
    return camera


# The frames of a file as a lazy array of p, t, c, z, y and x, or of single planes for a TIFF without
# OME axes, and the pixel size, 0 when the file has none
def _read(file: Path):
    import dask.array as da

    if file.suffix == ".zarr":
        import zarr

        root = zarr.open_group(file, mode="r")
        # One position is an image itself, several are the groups 0, 1, ... of the bioformats2raw layout
        images = [root]
        if "multiscales" not in root.attrs["ome"]:
            images = [root[name] for name in sorted((name for name in root.group_keys() if name.isdigit()), key=int)]
        multiscale = images[0].attrs["ome"]["multiscales"][0]
        scale = multiscale["datasets"][0]["coordinateTransformations"][0]["scale"]
        pixel_um = scale[-1] if "unit" in multiscale["axes"][-1] else 0.0
        return da.stack([da.from_zarr(image["0"]) for image in images]), pixel_um

    import tifffile

    # Every OME-TIFF of a recording describes all of its positions, so the first one opens them all
    tif = tifffile.TiffFile(file if file.is_file() else min(file.glob("*.tif*")))
    series = [da.from_zarr(series.aszarr(chunkmode="page")) for series in tif.series]
    if not tif.is_ome:
        return series[0].reshape(-1, *series[0].shape[-2:]), 0.0
    axes = tif.series[0].axes
    index = tuple(slice(None) if axis in axes else None for axis in "TCZYX")
    pixels = tifffile.xml2dict(tif.ome_metadata)["OME"]["Image"]
    pixels = (pixels[0] if isinstance(pixels, list) else pixels)["Pixels"]
    return da.stack([data[index] for data in series]), float(pixels.get("PhysicalSizeX", 0.0))


def _events(document: dict, camera: str) -> list[tuple[dict, dict]]:
    return [(entry["event"], entry["frames"][camera]) for entry in document["events"]
            if camera in entry["frames"]]


# Every burst counts its time points from 0, and the bursts follow each other on the time axis
def _time_index(event: dict, plan: dict) -> int:
    return event["burstIndex"] * plan["framesPerBurst"] + event["timeIndex"]


# Planes in the order they were taken, as p, t, c, z, y and x. A plane that a channel skipped is 0.
def _arrange(planes, document: dict, camera: str):
    plan = document["plan"]
    index = np.array([(event["positionIndex"], _time_index(event, plan), event.get("channelIndex", 0),
                       event["zIndex"]) for event, _ in _events(document, camera)])
    shape = (max(1, len(plan["positions"])), index[:, 1].max() + 1, max(1, len(plan.get("channels", []))),
             max(1, len(plan["zPositions"])))
    order = np.full(shape, len(planes))
    order[tuple(index.T)] = np.arange(len(index))
    order = order.ravel()
    if order.max() == len(planes):
        planes = np.concatenate([planes, np.zeros_like(planes[:1])])
    if not np.array_equal(order, np.arange(len(planes))):
        planes = planes[order]
    return planes.reshape(*shape, *planes.shape[-2:])


def _label(data, document: dict, camera: str, pixel_um: float, **attrs):
    import xarray

    plan = document["plan"]
    start = int(document["startedTimestampNs"])
    times = {}
    for event, frame in _events(document, camera):
        times.setdefault(_time_index(event, plan), (int(frame["timestampNs"]) - start) / 1e9)
    # A time point that every channel skipped has no frame, and takes a time between its neighbours
    coords = {"t": ("t", np.interp(np.arange(data.shape[1]), list(times), list(times.values())), {"units": "s"})}
    if plan["positions"]:
        coords["p"] = [position.get("label") or f"Position {index + 1}"
                       for index, position in enumerate(plan["positions"])]
    channels = plan.get("channels", [])
    if channels:
        coords["c"] = [channel["preset"] for channel in channels]
        if all(channel.get("color") for channel in channels):
            coords["color"] = ("c", [channel["color"] for channel in channels])
    if plan["zPositions"]:
        coords["z"] = ("z", np.array(plan["zPositions"], float), {"units": "µm"})
    if pixel_um:
        for axis, size in zip("yx", data.shape[-2:]):
            coords[axis] = (axis, np.arange(size) * pixel_um, {"units": "µm"})
    name = plan["baseName"] or camera
    if plan["baseName"] and len(plan["cameraIds"]) > 1:
        name = f"{name} {camera}"
    array = xarray.DataArray(data, coords, list("ptczyx"), name, {"camera": camera, "plan": plan, **attrs})
    return array.squeeze([axis for axis in "ptcz" if array.sizes[axis] == 1])

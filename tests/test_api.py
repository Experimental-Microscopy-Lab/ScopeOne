"""The main paths of the Local API on the Micro-Manager demo camera and on the Example Microscope."""

import time

import numpy as np
import pytest
import tifffile

from conftest import CAMERAS, MICROSCOPE_CAMERA, MICROSCOPE_FOCUS


# A frame taken after the call, as the newest frame at the call may have been exposed before it
def fresh_frame(scope, camera, timeout_s=10.0):
    deadline = time.monotonic() + timeout_s
    first = None
    while True:
        assert time.monotonic() < deadline, f"no new frame from {camera}"
        try:
            frame = scope.latest_raw_frame(camera)
        except RuntimeError:
            frame = None
        if frame is not None:
            if first is None:
                first = frame.frame_index
            elif frame.frame_index > first + 1:
                return frame
        time.sleep(0.02)


# The share of the power above a tenth of a cycle per pixel, without the mean, which measures the detail
# at the scale of the blur of the tests whatever the scale the processing bit depth gives the values.
# A Gaussian of sigma 2 pixels keeps a fifth of the power at that frequency and less above it.
def high_frequency_share(image):
    power = np.abs(np.fft.fft2(image - image.mean())) ** 2
    fy = np.fft.fftfreq(image.shape[0])[:, None]
    fx = np.fft.fftfreq(image.shape[1])[None, :]
    return power[np.hypot(fx, fy) > 0.1].sum() / power.sum()


def full_roi(scope, camera):
    scope.clear_roi(camera)
    return scope.get_roi(camera)


def test_version_and_capabilities(scope):
    assert scope.version()
    assert "configuration" in scope.capabilities()["operationGroups"]


def test_configuration_is_loaded(scope):
    assert set(CAMERAS) <= set(scope.camera_ids())
    assert MICROSCOPE_FOCUS in scope.z_stage_devices()


def test_preset_is_applied(scope):
    scope.set_config("Objective", "20X")
    assert scope.current_config("Objective") == "20X"
    scope.set_config("Objective", "10X")
    assert scope.current_config("Objective") == "10X"


def test_exposure_round_trip(scope, camera):
    scope.set_exposure(20.0, camera)
    assert scope.read_exposure(camera) == pytest.approx(20.0)
    scope.set_exposure(10.0, camera)


def test_roi_and_clear(scope, camera):
    full = full_roi(scope, camera)
    scope.set_roi(camera, 10, 20, 100, 50)
    assert scope.get_roi(camera) == (10, 20, 100, 50)
    assert full_roi(scope, camera) == full


def test_preview_delivers_new_frames(scope, camera):
    _, _, width, height = full_roi(scope, camera)
    scope.start_preview(camera)
    try:
        frame = fresh_frame(scope, camera)
    finally:
        scope.stop_preview(camera)
    assert frame.image.shape == (height, width)
    assert frame.image.dtype == np.uint16


def test_experiment_writes_ome_tiff(scope, camera, tmp_path):
    _, _, width, height = full_roi(scope, camera)
    scope.subscribe(["experiment_state"])
    document = scope.experiment_document()
    document["plan"].update(cameraIds=[camera], framesPerBurst=3, zPositions=[], streamToDisk=True,
                            saveDir=str(tmp_path), baseName="series", format="OmeTiff")
    scope.start_experiment(document)
    while (event := scope.wait_event(["experiment_state"], timeout=60))["data"]["state"] == "Running":
        pass
    assert event["data"]["state"] == "Completed", event["data"].get("error")
    [path] = event["data"]["paths"]
    with tifffile.TiffFile(path) as tif:
        assert tif.is_ome
        assert tif.series[0].axes == "TYX"
        assert tif.series[0].shape == (3, height, width)


# A scene with fine detail on each camera, which a blur visibly removes
SHARP_SCENE = {"Camera": ("Mode", "Fluorescent Beads"), MICROSCOPE_CAMERA: ("Pattern", "3D Beads")}


def test_live_processing_smooths_the_camera_frames(scope, camera):
    scope.set_property(camera, *SHARP_SCENE[camera])
    index = scope.add_processing_module("gaussian_blur", {"kernel_size": 9, "sigma": 2.0})
    scope.start_processing(camera)
    scope.start_preview(camera)
    try:
        raw = fresh_frame(scope, camera).image.astype(np.float64)
        deadline = time.monotonic() + 10
        processed = None
        while processed is None:
            assert time.monotonic() < deadline, f"no processed frame from {camera}"
            try:
                processed = scope.layer_frame(f"proc:{camera}").image.astype(np.float64)
            except RuntimeError:
                time.sleep(0.05)
    finally:
        scope.stop_preview(camera)
        scope.stop_processing()
        scope.remove_processing_module(index)
    assert processed.shape == raw.shape
    assert high_frequency_share(processed) < 0.5 * high_frequency_share(raw)


def test_microscope_focus_changes_the_image(scope):
    scope.set_property(MICROSCOPE_CAMERA, "Pattern", "3D Beads")
    scope.start_preview(MICROSCOPE_CAMERA)
    try:
        frames = []
        for z in (0.0, 15.0):
            scope.move_z_to(z, MICROSCOPE_FOCUS)
            assert scope.read_z_position(MICROSCOPE_FOCUS) == pytest.approx(z)
            frames.append(fresh_frame(scope, MICROSCOPE_CAMERA).image.astype(np.float64))
    finally:
        scope.stop_preview(MICROSCOPE_CAMERA)
        scope.move_z_to(0.0, MICROSCOPE_FOCUS)
    # The beads at one depth are sharp at one focus and spread at the other, so the pictures differ
    # far beyond the shot noise, which is about the square root of the counts
    difference = np.abs(frames[0] - frames[1]).mean()
    assert difference > 5 * np.sqrt(frames[0].mean())


def test_experiment_document_save_and_load(scope, tmp_path):
    document = scope.experiment_document()
    document["plan"].update(cameraIds=[MICROSCOPE_CAMERA], framesPerBurst=7, zPositions=[1.0, 2.0])
    path = scope.save_experiment(str(tmp_path / "plan.json"), document)
    loaded = scope.load_experiment(path)
    assert loaded["plan"]["framesPerBurst"] == 7
    assert loaded["plan"]["zPositions"] == [1.0, 2.0]


def test_processing_module_edit(scope):
    index = scope.add_processing_module("gaussian_blur", {"kernel_size": 5, "sigma": 1.0})
    try:
        scope.set_processing_module_parameters(index, {"kernel_size": 7})
        assert scope.processing_modules()[index]["parameters"]["kernel_size"] == 7
    finally:
        scope.remove_processing_module(index)
    assert scope.processing_modules() == []


def test_process_image_runs_the_pipeline(scope):
    image = np.zeros((64, 64), np.uint16)
    image[32, 32] = 4000
    index = scope.add_processing_module("gaussian_blur", {"kernel_size": 5, "sigma": 1.0})
    try:
        result = scope.process_image(image, bits_per_sample=12)
    finally:
        scope.remove_processing_module(index)
    assert result.image.shape == (64, 64)
    assert result.image[32, 32] < 4000
    assert result.image[32, 33] > 0


def test_config_group_edit(scope):
    scope.add_config_group("Gain", [{"device": MICROSCOPE_CAMERA, "property": "Gain", "value": "2"}])
    try:
        assert scope.configs("Gain") == ["Default"]
        scope.rename_config_preset("Gain", "Default", "Low")
        high = [{"device": MICROSCOPE_CAMERA, "property": "Gain", "value": "8"}]
        scope.set_config_preset("Gain", "High", high)
        assert scope.config_preset("Gain", "High") == high
        scope.set_config("Gain", "High")
        assert scope.get_property(MICROSCOPE_CAMERA, "Gain") == "8"
    finally:
        scope.remove_config_group("Gain")
        scope.set_property(MICROSCOPE_CAMERA, "Gain", "1")
    assert "Gain" not in scope.config_groups()


def test_camera_pixel_size(scope, camera):
    configured = scope.camera_pixel_size(camera)
    assert scope.set_camera_pixel_size(camera, 0.5) == pytest.approx(0.5)
    assert scope.camera_pixel_size(camera) == pytest.approx(0.5)
    # Zero returns to the size the hardware configuration gives
    assert scope.set_camera_pixel_size(camera, 0.0) == pytest.approx(configured)


def test_unknown_camera_is_refused(scope):
    with pytest.raises(RuntimeError):
        scope.camera_pixel_size("No Camera")


def test_action_log_records_api_changes(scope):
    scope.set_exposure(15.0, MICROSCOPE_CAMERA)
    entry = scope.action_log()[-1]
    assert (entry["origin"], entry["operation"]) == ("api", "set_exposure")
    assert entry["success"]
    scope.set_exposure(10.0, MICROSCOPE_CAMERA)

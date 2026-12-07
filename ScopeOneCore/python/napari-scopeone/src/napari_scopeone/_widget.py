"""The ScopeOne dock: live view, snap, exposure, presets and recording into napari layers."""

import os
import time

import numpy as np
import tifffile
from qtpy.QtWidgets import (
    QApplication,
    QComboBox,
    QDoubleSpinBox,
    QFileDialog,
    QFormLayout,
    QGroupBox,
    QHBoxLayout,
    QLabel,
    QLineEdit,
    QPushButton,
    QSpinBox,
    QVBoxLayout,
    QWidget,
)
from scopeone import ScopeOne

from ._workers import events, live_frames

_EVENTS = ["preview_state", "config_loaded", "config_unloaded", "experiment_state"]


class ScopeOneWidget(QWidget):
    def __init__(self, napari_viewer):
        super().__init__()
        self._viewer = napari_viewer
        self._scope = ScopeOne()
        self._live = None
        self._snaps = 0

        self._camera = QComboBox()
        self._live_button = QPushButton("Live")
        self._live_button.setCheckable(True)
        snap_button = QPushButton("Snap")
        self._exposure = QDoubleSpinBox()
        self._exposure.setRange(0.01, 100000.0)
        self._exposure.setDecimals(2)
        self._exposure.setSuffix(" ms")
        self._exposure.setKeyboardTracking(False)

        buttons = QHBoxLayout()
        buttons.addWidget(self._live_button)
        buttons.addWidget(snap_button)
        camera_form = QFormLayout()
        camera_form.addRow("Camera", self._camera)
        camera_form.addRow("Exposure", self._exposure)
        camera_form.addRow(buttons)

        self._presets = QFormLayout()
        presets_box = QGroupBox("Presets")
        presets_box.setLayout(self._presets)

        self._frames = QSpinBox()
        self._frames.setRange(1, 1000000)
        self._frames.setValue(1)
        self._interval = QDoubleSpinBox()
        self._interval.setRange(0.0, 86400000.0)
        self._interval.setSuffix(" ms")
        self._z_from = QDoubleSpinBox()
        self._z_to = QDoubleSpinBox()
        self._z_step = QDoubleSpinBox()
        for box in (self._z_from, self._z_to):
            box.setRange(-10000.0, 10000.0)
            box.setSuffix(" µm")
        self._z_step.setRange(0.0, 1000.0)
        self._z_step.setSuffix(" µm")
        self._folder = QLineEdit(os.path.expanduser("~"))
        browse = QPushButton("...")
        browse.setFixedWidth(28)
        folder_row = QHBoxLayout()
        folder_row.addWidget(self._folder, 1)
        folder_row.addWidget(browse)
        self._name = QLineEdit("scopeone")
        self._record_button = QPushButton("Record")
        record_form = QFormLayout()
        record_form.addRow("Time points", self._frames)
        record_form.addRow("Interval", self._interval)
        record_form.addRow("Z from", self._z_from)
        record_form.addRow("Z to", self._z_to)
        record_form.addRow("Z step", self._z_step)
        record_form.addRow("Folder", folder_row)
        record_form.addRow("Name", self._name)
        record_form.addRow(self._record_button)
        record_box = QGroupBox("Record (Z relative to the focus)")
        record_box.setLayout(record_form)

        self._status = QLabel()
        layout = QVBoxLayout(self)
        layout.addLayout(camera_form)
        layout.addWidget(presets_box)
        layout.addWidget(record_box)
        layout.addWidget(self._status)
        layout.addStretch(1)

        self._live_button.toggled.connect(self._set_live)
        snap_button.clicked.connect(self._snap)
        self._camera.currentTextChanged.connect(self._read_exposure)
        self._exposure.valueChanged.connect(self._write_exposure)
        browse.clicked.connect(self._browse)
        self._record_button.clicked.connect(self._record)

        self._events = events(_EVENTS)
        self._events.yielded.connect(self._on_event)
        self._events.start()
        # The loops outlived the window and wrote to deleted signals when napari quit
        QApplication.instance().aboutToQuit.connect(self._events.quit)
        QApplication.instance().aboutToQuit.connect(lambda: self._set_live(False))

        self._viewer.update_console({"scope": self._scope})
        self._reload()

    # The cameras and the presets of the loaded configuration
    def _reload(self):
        self._camera.blockSignals(True)
        self._camera.clear()
        self._camera.addItems(self._scope.camera_ids())
        self._camera.blockSignals(False)
        self._read_exposure()
        while self._presets.rowCount():
            self._presets.removeRow(0)
        for group in self._scope.config_groups():
            box = QComboBox()
            box.addItems(self._scope.configs(group))
            box.setCurrentText(self._scope.current_config(group))
            box.textActivated.connect(lambda preset, group=group: self._scope.set_config(group, preset))
            self._presets.addRow(group, box)

    def _read_exposure(self):
        camera = self._camera.currentText()
        if camera:
            self._exposure.blockSignals(True)
            self._exposure.setValue(self._scope.read_exposure(camera))
            self._exposure.blockSignals(False)

    def _write_exposure(self, value):
        self._scope.set_exposure(value, self._camera.currentText())

    def _set_live(self, on):
        camera = self._camera.currentText()
        if on and self._live is None:
            self._scope.start_preview(camera)
            self._live = live_frames(camera)
            self._live.yielded.connect(self._show_live)
            self._live.start()
        elif not on and self._live is not None:
            self._live.quit()
            self._live = None
            self._scope.stop_preview(camera)

    def _image_scale(self, camera):
        size = self._scope.camera_pixel_size(camera)
        return (size, size) if size > 0 else (1.0, 1.0)

    def _show_live(self, frame):
        if frame is None:
            return
        name = f"ScopeOne {frame.camera}"
        if name in self._viewer.layers:
            layer = self._viewer.layers[name]
            layer.data = frame.image
            layer.metadata.update(frame.metadata)
        else:
            low, high = np.percentile(frame.image, (0.1, 99.9))
            self._viewer.add_image(frame.image, name=name, scale=self._image_scale(frame.camera),
                                   units="µm", contrast_limits=(low, max(high, low + 1)),
                                   metadata=dict(frame.metadata))

    # The current frame as a layer of its own, for analysis that needs a frame that stays
    def _snap(self):
        camera = self._camera.currentText()
        if self._live is None:
            self._scope.start_preview(camera)
            frame = None
            while frame is None:
                try:
                    frame = self._scope.latest_raw_frame(camera)
                except RuntimeError:
                    time.sleep(0.02)
            self._scope.stop_preview(camera)
        else:
            frame = self._scope.latest_raw_frame(camera)
        self._snaps += 1
        low, high = np.percentile(frame.image, (0.1, 99.9))
        self._viewer.add_image(frame.image, name=f"Snap {self._snaps}", scale=self._image_scale(camera),
                               units="µm", contrast_limits=(low, max(high, low + 1)),
                               metadata=dict(frame.metadata))

    def _browse(self):
        folder = QFileDialog.getExistingDirectory(self, "Folder", self._folder.text())
        if folder:
            self._folder.setText(folder)

    def _z_positions(self):
        step = self._z_step.value()
        if step <= 0 or self._z_from.value() == self._z_to.value():
            return []
        focus = self._scope.read_z_position()
        low, high = sorted((self._z_from.value(), self._z_to.value()))
        count = int(round((high - low) / step)) + 1
        return [focus + low + index * step for index in range(count)]

    def _record(self):
        document = self._scope.experiment_document()
        plan = document["plan"]
        plan.update(
            cameraIds=[self._camera.currentText()],
            framesPerBurst=self._frames.value(),
            mdaIntervalMs=self._interval.value(),
            zPositions=self._z_positions(),
            streamToDisk=True,
            saveDir=self._folder.text(),
            baseName=self._name.text(),
            format="OmeTiff",
        )
        self._recorded_plan = dict(plan)
        self._scope.start_experiment(document)
        self._record_button.setEnabled(False)
        self._status.setText("Recording")

    def _on_event(self, event):
        if event is None:
            return
        name, data = event["event"], event["data"]
        if name in ("config_loaded", "config_unloaded"):
            self._reload()
        elif name == "preview_state" and not data["running"] and self._live is not None:
            self._live_button.setChecked(False)
        elif name == "experiment_state" and data["state"] != "Running":
            self._record_button.setEnabled(True)
            self._status.setText(data["state"] if not data.get("error") else data["error"])
            if data["state"] == "Completed":
                for path in data.get("paths", []):
                    if path.endswith((".tif", ".tiff")):
                        self._open_recording(path)

    # A recording as one layer with the axes of its OME metadata and the scale of its plan
    def _open_recording(self, path):
        plan = self._recorded_plan
        with tifffile.TiffFile(path) as tif:
            series = tif.series[0]
            axes = series.axes
            data = series.asarray()
        pixel = self._image_scale(plan["cameraIds"][0])[0]
        z = plan["zPositions"]
        step = {
            "T": plan["mdaIntervalMs"] / 1000.0 if plan["mdaIntervalMs"] > 0 else 1.0,
            "Z": abs(z[1] - z[0]) if len(z) > 1 else 1.0,
            "Y": pixel,
            "X": pixel,
        }
        unit = {"T": "s", "Z": "µm", "Y": "µm", "X": "µm"}
        low, high = np.percentile(data, (0.1, 99.9))
        self._viewer.add_image(
            data,
            name=os.path.basename(path).split(".")[0],
            scale=[step.get(axis, 1.0) for axis in axes],
            units=[unit.get(axis, "pixel") for axis in axes],
            axis_labels=[axis.lower() for axis in axes],
            contrast_limits=(low, max(high, low + 1)),
            metadata={"path": path, "plan": plan},
        )

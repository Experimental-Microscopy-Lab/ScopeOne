"""The ScopeOne dock: live view, snap, exposure, presets and recording into napari layers."""

import os
import threading
import time

from qtpy.QtCore import QEvent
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

from ._layers import contrast
from ._link import follow, recording, snap


# The default recording name of the Qt window, the time the name was made
def _timestamp_name():
    return time.strftime("%Y%m%d_%H%M%S")


class ScopeOneWidget(QWidget):
    def __init__(self, napari_viewer):
        super().__init__()
        self._viewer = napari_viewer
        self._scope = None
        self._previews = []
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
        self._folder = QLineEdit(os.path.expanduser("~"))
        browse = QPushButton("...")
        browse.setFixedWidth(28)
        folder_row = QHBoxLayout()
        folder_row.addWidget(self._folder, 1)
        folder_row.addWidget(browse)
        self._name = QLineEdit(_timestamp_name())
        self._record_button = QPushButton("Record")
        record_form = QFormLayout()
        record_form.addRow("Time points", self._frames)
        record_form.addRow("Interval", self._interval)
        record_form.addRow("Folder", folder_row)
        record_form.addRow("Name", self._name)
        record_form.addRow(self._record_button)
        record_box = QGroupBox("Record")
        record_box.setLayout(record_form)

        self._controls = QWidget()
        controls = QVBoxLayout(self._controls)
        controls.setContentsMargins(0, 0, 0, 0)
        controls.addLayout(camera_form)
        controls.addWidget(presets_box)
        controls.addWidget(record_box)
        self._status = QLabel()
        self._status.setWordWrap(True)
        layout = QVBoxLayout(self)
        layout.addWidget(self._controls)
        layout.addWidget(self._status)
        layout.addStretch(1)

        self._live_button.clicked.connect(self._set_live)
        snap_button.clicked.connect(self._snap)
        self._camera.currentTextChanged.connect(self._read_camera)
        self._exposure.valueChanged.connect(self._write_exposure)
        browse.clicked.connect(self._browse)
        self._record_button.clicked.connect(self._record)

        self._controls.setEnabled(False)
        self._drawn = threading.Event()
        self._drawn.set()
        self._link = follow(self._drawn)
        self._link.yielded.connect(self._on_event)
        self._link.start()
        # The loop outlived the window and wrote to deleted signals when napari quit
        QApplication.instance().aboutToQuit.connect(self._link.quit)

    # napari takes a closed dock out of its window but keeps the widget, and its loop then opened
    # every recording a second time beside the loop of a new dock
    def changeEvent(self, event):
        if event.type() == QEvent.Type.ParentChange and self.parent() is None:
            self._link.quit()
        super().changeEvent(event)

    # The cameras and the presets of the loaded configuration
    def _reload(self):
        self._camera.blockSignals(True)
        self._camera.clear()
        self._camera.addItems(self._scope.camera_ids())
        self._camera.blockSignals(False)
        while self._presets.rowCount():
            self._presets.removeRow(0)
        for group in self._scope.config_groups():
            box = QComboBox()
            box.addItems(self._scope.configs(group))
            # A group whose devices match no preset showed its first one, so it is left empty
            box.setCurrentIndex(box.findText(self._scope.current_config(group)))
            box.textActivated.connect(self._set_preset)
            self._presets.addRow(group, box)
        self._read_camera()

    def _set_preset(self, preset):
        self._scope.set_config(self._presets.labelForField(self.sender()).text(), preset)

    def _show_preset(self, group, preset):
        for row in range(self._presets.rowCount()):
            box = self._presets.itemAt(row, QFormLayout.ItemRole.FieldRole).widget()
            if self._presets.labelForField(box).text() == group:
                box.setCurrentIndex(box.findText(preset))

    def _read_camera(self):
        camera = self._camera.currentText()
        self._live_button.setChecked(camera in self._previews)
        if camera:
            self._show_exposure(self._scope.read_exposure(camera))

    def _show_exposure(self, exposure_ms):
        self._exposure.blockSignals(True)
        self._exposure.setValue(exposure_ms)
        self._exposure.blockSignals(False)

    def _write_exposure(self, value):
        self._scope.set_exposure(value, self._camera.currentText())

    # ScopeOne answers with preview_state, which the frames and the button follow, whoever started it
    def _set_live(self, on):
        camera = self._camera.currentText()
        self._live_button.setChecked(camera in self._previews)
        if on:
            self._scope.start_preview(camera)
        else:
            self._scope.stop_preview(camera)

    def _show_frame(self, frame, pixel_um):
        name = f"ScopeOne {frame.camera}"
        if name in self._viewer.layers:
            layer = self._viewer.layers[name]
            layer.data = frame.image
        else:
            layer = self._viewer.add_image(frame.image, name=name, contrast_limits=contrast(frame.image))
        # The pixel size follows the objective, also while the layer exists
        layer.scale = (pixel_um or 1.0,) * 2
        layer.units = "µm" if pixel_um else "pixel"
        layer.metadata = dict(frame.metadata)

    # The frame comes with image_snapped, as the snaps of ScopeOne and of scripts do
    def _snap(self):
        snap(self._camera.currentText()).start()

    def _add_layers(self, worker, name=None):
        def add(layers):
            for data, options, _ in layers:
                self._viewer.add_image(data, **(options | {"name": name} if name else options))

        worker.returned.connect(add)
        worker.start()

    def _browse(self):
        folder = QFileDialog.getExistingDirectory(self, "Folder", self._folder.text())
        if folder:
            self._folder.setText(folder)
            self._name.setText(_timestamp_name())

    def _record(self):
        document = self._scope.experiment_document()
        plan = document["plan"]
        plan.update(
            cameraIds=[self._camera.currentText()],
            framesPerBurst=self._frames.value(),
            mdaIntervalMs=self._interval.value(),
            zPositions=[],
            streamToDisk=True,
            saveDir=self._folder.text(),
            baseName=self._name.text().strip() or _timestamp_name(),
            format="OmeTiff",
        )
        self._scope.start_experiment(document)

    def _on_event(self, event):
        name, data = event
        if name == "frames":
            self._drawn.set()
            for frame, pixel_um in data:
                self._show_frame(frame, pixel_um)
        elif name == "disconnected":
            if self._scope is not None:
                self._scope.close()
            self._controls.setEnabled(False)
            self._status.setText(data)
        elif name == "connected":
            self._scope = ScopeOne()
            self._viewer.update_console({"scope": self._scope})
            self._previews = data["runningPreviews"]
            self._status.clear()
            self._record_button.setEnabled(True)
            self._controls.setEnabled(True)
            # A configuration that still loads refuses requests, and sends config_loaded when it is done
            if not data["configurationOperationRunning"]:
                self._reload()
        elif name in ("config_loaded", "config_unloaded"):
            self._reload()
        elif name == "preview_state":
            self._previews = data["cameraIds"]
            self._live_button.setChecked(self._camera.currentText() in self._previews)
        elif name == "exposure_changed":
            if data["cameraId"] == self._camera.currentText():
                self._show_exposure(data["exposureMs"])
        elif name == "config_group_changed":
            self._show_preset(data["group"], data["config"])
        elif name == "image_snapped":
            self._snaps += 1
            self._add_layers(recording(data["sessionId"], []), f"Snap {self._snaps}")
        elif name == "experiment_state":
            self._record_button.setEnabled(data["state"] != "Running")
            self._status.setText(data.get("error") or data["state"])
            if data["state"] in ("Completed", "Canceled"):
                self._add_layers(recording(data["experimentId"], data["paths"]))

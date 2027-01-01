# ScopeOne Drivers

A ScopeOne driver exposes hardware to ScopeOne through the `scopeone::DriverSDK` C++ interface (or, for simple serial instruments, a JSON profile run by the bundled Serial driver).

ScopeOne runs each device in its own isolated `ScopeOne_DriverHost` process so a crash in a driver or vendor SDK never takes down the main application. Micro-Manager remains a separate provider whose device adapters are loaded directly from `.cfg` files and are not ScopeOne drivers.

**Contents:** [Bundled Drivers](#bundled-drivers) · [Device Model](#device-model) · [Writing a C++ Driver](#writing-a-c-driver) · [Declaring Devices in the Configuration](#declaring-devices-in-the-configuration) · [Installing a Driver](#installing-a-driver) · [Serial JSON Profiles](#serial-json-profiles)

---

## Bundled Drivers

| Driver | Folder | Purpose & Reference Template |
| --- | --- | --- |
| **Example Camera** | [`ExampleCamera/`](ExampleCamera/) | Simulated camera rendering test patterns (template for `Camera` drivers). Also provides `Example Microscope`, a `Hub` combining a camera, a Z stage and an XY stage for the 3D Beads and USAF Target scenes, and a light device (`State` + `Power`). |
| **Example PMT** | [`ExamplePmt/`](ExamplePmt/) | Simulated PMT (template for `SignalSource` drivers). |
| **NI-DAQmx** | [`NIDaqmx/`](NIDaqmx/) | National Instruments DAQ devices via the NI-DAQmx runtime. Exposes timed DAQ tasks (`Daq`) and analog inputs as `SignalSource` channels sharing one sample clock. |
| **Serial Devices** | [`Serial/`](Serial/) | Generic driver that runs ASCII serial instruments described by JSON files in [`Serial/profiles/`](Serial/profiles/) (e.g., Cobolt 05-01 lasers). |

---

## Device Model

A driver's `createDevice()` returns a `Device` that owns its properties and implements whichever capability interfaces match the hardware:

| Interface | Capability |
| --- | --- |
| `Camera` | Frame acquisition, exposure, binning, gain, ROI, and events |
| `XYStage` | XY stage positioning |
| `ZStage` | Z focus positioning, with optional hardware sequences |
| `Shutter` | Open and close control |
| `StateDevice` | Discrete labeled positions (e.g., filter wheels) |
| `Autofocus` | Autofocus execution |
| `PropertyNotifier` | Reports properties that change without a write |
| `SignalSource` | Sample chunks or photon events with scan markers |
| `Daq` | Timed DAQ session tasks and input channels |
| `Hub` | Multi-device container listing peripherals via `peripherals()` |

### Single Devices vs. Hubs

- **Single device:** A standalone device (such as `ExampleCamera`) implements its capability interface directly and leaves `deviceId` empty in calls and frames.
- **Hub device:** A multi-peripheral device (such as a DAQ board or `Example Microscope`) implements `Hub`, lists its sub-devices in `peripherals()`, and dispatches calls by `deviceId`.

### Camera Conventions

- Cameras report binning via `getBinning()` and gain via `getGain()` (returning `false` if unsupported).
- Following Micro-Manager conventions, binning is set through a property named `Binning`, ROIs are expressed in binned pixels, and ScopeOne scales calibrated pixel size by the binning factor.

All SDK headers live in [`ScopeOneCore/sdk/include/scopeone/`](../ScopeOneCore/sdk/include/scopeone/) and are aggregated by `DriverSDK.h`. The current driver API version (`ScopeOneDriverApiVersion` in `scopeone/DriverManifest.h`) is **5**.

---

## Writing a C++ Driver

A C++ driver is a standalone Qt plugin shared library that links only `scopeone::DriverSDK` and `Qt6::Core`. Because `ScopeOne_DriverHost` does not link `ScopeOneCore`, drivers cannot include or call Core internals (enforced at build time).

### 1. Define the Manifest (`driver.json`)

Place `driver.json` beside `CMakeLists.txt`:

```json
{
  "id": "my.camera",
  "name": "My Camera",
  "version": "1.0.0",
  "scopeOneApi": 5,
  "kind": "driver"
}
```

`scopeone_add_driver()` generates `scopeone_driver.json` from this file with the Core version embedded.

### 2. Implement the `Driver` Entry Class

`ScopeOne_DriverHost` loads the plugin via Qt's plugin loader and invokes `createDevice()` with one of `deviceNames()` (a driver returning an empty list validates the name inside `createDevice()`).

```cpp
class MyCameraDriver final : public QObject, public scopeone::core::Driver
{
    Q_OBJECT
    Q_PLUGIN_METADATA(IID ScopeOneDriver_iid FILE "scopeone_driver.json")
    Q_INTERFACES(scopeone::core::Driver)

public:
    QString driverId() const override;
    QStringList deviceNames() const override;
    scopeone::core::DevicePtr createDevice(const QString& name,
                                           const QVariantMap& preInitProperties,
                                           QString* errorMessage) override;
};
```

- **Pre-init properties:** Override `preInitProperties(deviceName, values)` to declare properties needed before device creation (name, default, allowed values). The GUI configuration editor queries these via `ScopeOne_DriverHost --describe` without starting hardware.
- **Reference implementations:** Start from [`ExampleCamera/ExampleCameraDriver.cpp`](ExampleCamera/ExampleCameraDriver.cpp) for cameras/hubs, [`ExamplePmt/ExamplePmtDriver.cpp`](ExamplePmt/ExamplePmtDriver.cpp) for signal sources, or [`NIDaqmx/NIDaqmxDriver.cpp`](NIDaqmx/NIDaqmxDriver.cpp) for DAQ hardware.

### 3. Configure CMake and Build

Build and install `ScopeOneCore` first (`./scripts/build.sh` or `.\scripts\build.ps1`), then build your driver as a separate CMake project:

```cmake
cmake_minimum_required(VERSION 3.23)
project(MyCamera LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_AUTOMOC ON)

find_package(Qt6 REQUIRED COMPONENTS Core)
find_package(ScopeOneCore CONFIG REQUIRED)

add_library(MyCamera MODULE MyCamera.cpp driver.json)
target_link_libraries(MyCamera PRIVATE scopeone::DriverSDK Qt6::Core)
scopeone_add_driver(MyCamera)
```

- Point `CMAKE_PREFIX_PATH` at `ScopeOneCore/install` and the exact Qt installation used by ScopeOne (`vcpkg_installed/<triplet>` or the `--qt` directory).
- Drivers in this folder build into `drivers/build` and install into `ScopeOneCore/install/bin/drivers` (`.\scripts\build.ps1 --target drivers` builds only drivers).
- **ABI compatibility:** Build with the same compiler, Qt version, and Core `MAJOR.MINOR` release (from [`VERSION`](../VERSION)). ScopeOne rejects mismatched drivers and reports the required release.

---

## Declaring Devices in the Configuration

ScopeOne devices are declared in standard `.cfg` files using directive lines that Micro-Manager ignores, so the same file remains openable in Micro-Manager:

```text
ScopeOneDevice,<label>,<driver id>,<device name>
ScopeOneProperty,<label>,<property>,<value>
ScopeOneConfigGroup,<group>,<preset>,<device id>,<property>,<value>
ScopeOneLightSource,<name>,<device id>,Enable,<property>,<on value>,<off value>
ScopeOneLightSource,<name>,<device id>,Power,<property>
ScopeOneLightSource,<name>,<device id>,Reading,<property>
ScopeOneLimit,<device id>,<property>,<min>,<max>
```

- `<label>` names the device line and must be unique in the file; `Core` and `All` are reserved, and a label has no dot.
- `<device id>` is the id of a device in ScopeOne: `<label>.<id>` for a device the driver gives an id, such as `Example Microscope.zstage`, and `<label>` for a device with the empty id. The id a driver gives a device names what the device is (`camera`, `zstage`, `xystage`), not what it is used for; the use is a Core role such as `Focus`. The id must not change between driver versions.
- `<driver id>` matches `id` in `driver.json` (or the stem of a Serial JSON file), and `<device name>` is one of `deviceNames()`.
- `ScopeOneProperty` lines supply pre-init properties to `createDevice()` and apply post-init properties after startup.
- `ScopeOneConfigGroup` adds a preset entry and merges with Micro-Manager presets of the same group and name.

```text
ScopeOneDevice,Example Camera,example.camera,Example Camera
ScopeOneConfigGroup,Channel,FITC,Example Camera,Pattern,Gradient
ScopeOneDevice,Laser 488,cobolt-05-01,Laser
ScopeOneProperty,Laser 488,Port,COM3
ScopeOneProperty,Laser 488,BaudRate,115200
ScopeOneConfigGroup,Laser,Off,Laser 488,Laser,Off
ScopeOneConfigGroup,Laser,On,Laser 488,Laser,On
```

See [`config/ScopeOne_MM_demo.cfg`](../config/ScopeOne_MM_demo.cfg) (mixed Micro-Manager + ScopeOne) and [`config/ScopeOne_demo.cfg`](../config/ScopeOne_demo.cfg) (ScopeOne only) for complete examples.

### Light Sources (`ScopeOneLightSource`)

Declares rows in the **Light Sources** panel of the Control dock (works with both ScopeOne and Micro-Manager devices; each role may reference a different device):

- `Power` is required.
- `Enable` is optional and defines on/off values; `Reading` is optional and polled once per second.
- Units at the end of the property name (e.g., `Power Setpoint [mW]`) are displayed automatically. Unloaded channels are hidden.

```text
ScopeOneLightSource,561,Laser 488,Enable,Laser,On,Off
ScopeOneLightSource,561,Laser 488,Power,Power Setpoint [mW]
ScopeOneLightSource,561,Laser 488,Reading,Power Reading [W]
```

### Hardware Safety Limits (`ScopeOneLimit`)

Restricts any numeric property (on ScopeOne or Micro-Manager devices) to `[min, max]`. Stage axes use `X`, `Y`, and `Z` (in µm; Micro-Manager Z-stage `Position` is mapped to `Z`), and camera exposure uses `Exposure` (in ms).

Core enforces limits across the GUI, Local API, MCP, presets, experiments, and stage mosaics. Out-of-range values are never clamped; commands fail with an explicit error (and experiments/mosaics are rejected before starting):

```text
ScopeOneLimit,ZStage,Z,0,2500
ScopeOneLimit,XYStage,X,-20000,20000
ScopeOneLimit,XYStage,Y,-20000,20000
ScopeOneLimit,Camera,Exposure,0.1,2000
ScopeOneLimit,Laser 488,Power Setpoint [mW],0,30
```

### Editing in the GUI

- **Tools → Hardware Configuration:** Add/remove ScopeOne devices and pre-init properties (**Devices**), configure Core roles and light sources (**Roles**), and edit `ScopeOneLimit` ranges (**Limits**). Device changes reload the configuration; role, light source, and limit changes take effect without restarting devices.
- **Preset Editor (Control dock):** Creates and edits config groups and presets for both Micro-Manager and ScopeOne devices, saving immediately to the active `.cfg` file.

---

## Installing a Driver

Open **Tools → Drivers** to view discovered drivers, status, location, and library versions:

- **Install Driver…** copies a driver library folder into the user application data `drivers/` directory.
- **Install Device Description…** copies a single Serial JSON profile into the same directory.
- ScopeOne also loads drivers and profiles from `drivers/` next to the ScopeOne executable.

Drivers are scanned when a configuration is loaded, so newly installed drivers become available on the next configuration load without restarting ScopeOne.

---

## Serial JSON Profiles

For simple ASCII serial instruments (lasers, shutters, controllers), the bundled [`Serial/`](Serial/) driver can run a device directly from a JSON description file under [`Serial/profiles/`](Serial/profiles/) with no C++ code required.

- The filename stem becomes the `<driver id>` (e.g., `cobolt-05-01.json` → `cobolt-05-01`).
- Pre-init properties are `Port`, `BaudRate`, and `AnswerTimeout` (matching Micro-Manager serial adapters), plus `Description File` (set automatically by ScopeOne).
- On open, every property with a `get` query is read once; properties that return an error are omitted so one profile can cover multiple firmware revisions.

<details>
<summary><strong>Serial JSON schema and Cobolt 05-01 example</strong></summary>

```json
{
  "name": "Cobolt 05-01",
  "devices": ["Laser"],
  "serial": {"BaudRate": 115200, "parity": "none", "stopBits": 1, "flowControl": "none"},
  "terminator": {"write": "\r", "read": "\r\n"},
  "setReply": "OK",
  "error": "[Ee]rror",
  "AnswerTimeout": 500,
  "properties": {
    "Laser": {"type": "enum", "get": "l?", "set": "l{value}", "values": {"Off": "0", "On": "1"}},
    "Operating Mode": {"type": "enum", "get": "gom?",
                       "values": {"Off": "0", "Waiting for Temperatures": "1", "Waiting for Key": "2",
                                  "Warming Up": "3", "Completed": "4", "Fault": "5", "Aborted": "6",
                                  "Waiting for Remote": "7", "Standby": "8"}},
    "Power Setpoint [mW]": {"type": "float", "get": "glp?", "set": "slp {value}",
                       "min": 0, "max": {"get": "gmlp?"}},
    "Power Reading [W]": {"type": "float", "get": "pa?"},
    "Fault": {"type": "enum", "get": "f?",
              "values": {"No Fault": "0", "TEC Fault": "1", "Interlock": "3", "Current Clamp": "4"}},
    "Clear Fault": {"type": "action", "set": "cf"},
    "Model": {"type": "string", "get": "glm?"},
    "Serial Number": {"type": "string", "get": "gsn?"},
    "Operating Hours": {"type": "string", "get": "hrs?"}
  }
}
```

#### Top-Level Fields

| Field | Description |
| --- | --- |
| `name` | Display name shown in **Tools → Drivers** |
| `devices` | Device names selectable in `ScopeOneDevice` |
| `serial` | `BaudRate`, `parity` (`none`, `even`, `odd`), `stopBits` (`1`, `2`), `flowControl` (`none`, `hardware`, `software`) |
| `terminator` | `write` appended to outgoing commands; `read` terminates each reply line |
| `setReply` | Expected reply line for `set` commands |
| `error` | Regex matching device error lines |
| `ack` | Optional second acknowledgement line after a command |
| `AnswerTimeout` | Reply line timeout in ms (default `500`) |
| `properties` | Map of property names to descriptors |
| `shutter` | Optional `{property, open, closed}` mapping that exposes the `Shutter` interface |

#### Property Fields

| Field | Description |
| --- | --- |
| `type` | `float`, `int`, `enum`, `string`, or `action` (single value `Run`) |
| `get` | Query command (omit for write-only cached properties) |
| `set` | Write command using `{value}` placeholder (omit for read-only properties) |
| `parse` | Optional regex applied to `get` reply (first capture group is used) |
| `values` | For `enum`: map of UI labels to protocol tokens |
| `min`, `max` | For `float`/`int`: numeric bounds (`max` may be `{"get": "..."}` queried on open) |

</details>

# Contributing & Development Guidelines

These guidelines apply to everyone contributing to ScopeOne. For build setup, see [README.md](README.md) (`powershell -ExecutionPolicy Bypass -File .\scripts\build.ps1 --run` on Windows; `./scripts/build.sh --run` on Linux and macOS).

Each rule explains **why** it exists. When a rule and its reason disagree in a specific case, follow the reason and explain it in your pull request.

**Contents:** [Philosophy](#philosophy) · [Architecture Boundaries](#architecture-boundaries) · [Coding Principles](#coding-principles) · [C++ & Qt Style](#c--qt-style) · [Hardware & Frame Path](#hardware--frame-path) · [Submitting Changes](#submitting-changes) · [Versioning](#versioning)

---

## Philosophy

- **C++ for the real-time path, Python for scientific extensibility.** Hardware control, acquisition, recording, display, and frame-rate-critical processing are written in C++ with Qt so they stay fast, predictable, and cross-platform (Windows, Linux, macOS). Python and the Local API open the platform to Python's rich scientific ecosystem for custom processing steps, offline analysis, and experiment scripts. Each Python processing module runs in its own process so a slow or broken script never stalls the microscope. When a Python method is needed at full frame rate, it is rewritten in C++.
- **One unified processing pipeline.** Frames from every camera enter the same pipeline regardless of platform or hardware. CPU C++ modules, CUDA GPU modules, ONNX models, and Python functions all plug in the same way, so adding a method automatically makes it available in live view, recording, and the Local API.

---

## Architecture Boundaries

### Dependency Layers

Dependencies point strictly one way. A lower layer never knows about a higher one: Core never includes from `src/`, and drivers never include Core internals.

| Layer | Location | Namespace | Allowed Dependencies |
| --- | --- | --- | --- |
| **Core** | `ScopeOneCore/` | `scopeone::core`, `core::internal`, `core::imageops`, `core::internal::cuda`, `core::internal::inference` | Qt Core, OpenCV, MMCore, ScopeWriter; CUDA & ONNX Runtime when enabled. **No Qt Widgets.** |
| **Application** | `src/` | `scopeone::ui` | Core public headers, Qt Widgets |
| **MCP Server** | `src/ScopeOneMcpServer.cpp` | *(none)* | Qt Core, Qt Network, Local API protocol. **Not Core.** |
| **Drivers** | `drivers/` | Driver's own | `scopeone::DriverSDK` only |
| **Python Client** | `ScopeOneCore/python/scopeone/` | `scopeone` | Local API protocol |
| **napari Plugin** | `ScopeOneCore/python/napari-scopeone/` | `napari_scopeone` | `scopeone`, `napari` |

### Key Boundary Rules

- **Narrow entry points.** External code enters Core only through `ScopeOneCore/include/scopeone/` and the `ScopeOneCore` facade. `ScopeOneCore/internal/` is private to Core. Drivers see only `ScopeOneCore/sdk/` (enforced by the build).
- **Decide the layer first.** Anything that must work headless (acquisition, hardware, processing, recording, data models) goes in Core and is exposed through the Local API before getting a UI widget. Pure presentation changes go in `src/`. Hardware-specific code goes in `drivers/`.
- **Tools (`src/tools/`).** A Tools-menu window with its own state and workflow lives in its own folder under `src/tools/`, uses only public Core headers plus `ToolContext` (`src/tools/ToolContext.h`), and self-registers with `SCOPEONE_REGISTER_TOOL` (no edits to `MainWindow` or CMake). Its underlying algorithm belongs in Core. Stateless image-in/image-out commands belong in the image menus, not Tools.
- **Public extension points.** Drivers and Python processing modules are the only public extension points, and both run out-of-process. Built-in C++, CUDA (`src/cuda`), and ONNX (`src/inference`) modules live in Core (`-DSCOPEONE_ENABLE_CUDA=OFF` builds without CUDA). DriverHost messages are internal and documented in [ScopeOneCore/DRIVERHOST_PROTOCOL.md](ScopeOneCore/DRIVERHOST_PROTOCOL.md).
- **Python API scope.** `scopeone.ScopeOne` controls a running app and transfers frames as NumPy arrays; it does not reimplement analysis NumPy already provides. `scopeone.processing` runs user Python functions as pipeline modules.
- **Namespaces.** Use the namespaces in the table above; do not introduce extra nesting levels.
- **Threading.** The GUI thread **never blocks** (no waiting on hardware, disk I/O, DriverHost, or processing). Long work runs on a worker and reports back via queued signals. Any state shared across threads must be guarded by a mutex or atomic with an adjacent comment naming the threads that access it.

---

## Coding Principles

### Scope & Simplicity

- **Solve a real problem.** Write code for a need that exists now. Do not add speculative APIs, options, or extension points "for later."
- **No dead code or leftovers.** Delete unused functions, unconnected signals, unread members, commented-out code, `#if 0` blocks, unused files, and stray debug output. Git keeps history. Any `TODO` must state what is missing and why it is deferred.
- **No duplication, within reason.** On the second occurrence of identical logic, extract a helper in the lowest layer both callers already depend on. Do not pull code down into Core just for one distant caller; a small local copy beats a wrong dependency.
- **Keep `src/` flat.** Split files by responsibility; avoid tiny files or unnecessary new subfolders.

### Errors, Invariants & Assertions

- **Separate real errors from invariants.**
  - *Real errors* can happen at runtime (user input, files, hardware, DriverHost, Python workers, network). Always check them and return or log an actionable error naming the failing device or file. Never swallow errors or use blind `catch (...)`.
  - *Invariants* are internal guarantees (constructor-initialized members, wired Core managers, already-validated values). State them once where established; do not re-check them defensively at every use or write unreachable fallback branches for obsolete formats/versions.
- **State what must hold.** Document non-type-checked invariants with `Q_ASSERT` / `Q_ASSERT_X` (with a message) and `Q_UNREACHABLE()` after exhaustive `switch` statements so violations fail loudly in debug builds. Never assert on external input; validate it instead.

### Structure & Readability

- **Keep functions short and single-purpose.** Past ~60 lines, look for a cohesive helper (a predicate loop, widget/response builder, or extracted lambda). Long `setup` functions that simply invoke sub-setup helpers are fine.
- **Return early.** Handle trivial or error cases first to keep the main path flat. Omit `else` after `return`, `continue`, or `break`.
- **Single source of truth.** Build responses, messages, settings keys, and file names via dedicated helpers. Never compute the same fact (such as active layer or button enabled state) in two places; call one shared function so rules cannot drift.
- **Clear names and "why" comments.** Avoid cryptic abbreviations, generic `Manager`/`Helper` names, or numbered variants. Booleans read as questions (`isReady`, `hasCamera`). Comments explain *why*, not *what*; document units, ownership, threading, and failure conditions on public functions when the name alone is not enough.

---

## C++ & Qt Style

Match surrounding layout. Do not reformat untouched lines or send style-only PRs.

### Formatting & Naming

| Element | Convention |
| --- | --- |
| Standard | **C++20** |
| Indentation / Line width | 4 spaces (no tabs), braces on their own line, 100 columns |
| Headers | Start with `#pragma once`; forward-declare where pointer/reference suffices |
| Include order | Own header → ScopeOne headers → Qt & third-party → C++ standard library |
| Types / Functions & vars / Members / Constants | `PascalCase` / `camelCase` / `m_name` / `kName` |
| Enums | `enum class` (never plain `enum`) |

### C++ Conventions

- Use `auto` only when the type is obvious on the right-hand side, or for iterators and lambdas.
- Never put `using namespace` in headers.
- QObjects are owned by their Qt parent; other owned heap memory uses `std::unique_ptr`. No bare `delete`.
- Use `QStringLiteral` for constant strings and `tr()` for user-visible text.
- ScopeOne code does not throw. Catch exceptions from MMCore, OpenCV, and ONNX Runtime at the call site and convert them into error values or log entries.
- Casts: `qobject_cast` for QObjects, `static_cast` otherwise; `dynamic_cast` only across library boundaries.
- Logging: use `qWarning` for real problems; never commit `qDebug`.

### Qt Conventions

- **Connect once.** Wire signals/slots during construction using function-pointer syntax and emit with `emit`. Never call `connect` inside repeated handlers without disconnecting the previous object first.
- **Always pass a receiver context.** For lambdas, write `connect(sender, &S::sig, this, [...] { ... })` so the connection disconnects automatically on destruction. Capture `this` only with a context object.
- **Signals are facts, slots are actions.** Name signals after what happened (`layerRemoved`), not what to do. Do not emit from a setter when the value did not change.
- **Block feedback loops intentionally.** Use `QSignalBlocker` in one place per panel when programmatically updating widgets from model state.
- **Avoid dangling references & container mutation.** `QMap::value()` and `QHash::value()` return copies; use `constFind`, `std::as_const`, or a named copy. Never mutate a container while iterating over it. Do not inherit from Qt containers.
- **Thread safety & hygiene.** Connect worker-to-widget signals as queued and never touch worker data from the GUI thread. Include `Q_OBJECT` in every `QObject` subclass, mark overrides with `override`, place file-local helpers in an anonymous namespace, avoid variable shadowing, compare floats with `qFuzzyCompare`, and give both branches of `?:` the same type.

---

## Hardware & Frame Path

- **Nothing moves without a request.** Loading a config, opening a window, or reading a property must never move a stage, open a shutter, or change exposure. Hardware motion and writes occur only from explicit user actions or started acquisition plans (and require confirmation in Local API / MCP when mutating hardware or data).
- **Hardware calls can fail and can be slow.** Every call into a device, MMCore, or DriverHost needs an error path naming the device and an appropriate timeout with a comment explaining why that value was chosen.
- **Keep the frame path hot.** Avoid per-frame copies, allocations, conversions, logging, string formatting, or locks held across calls unless explicitly justified. Frames travel through the shared ring buffer and are read by index.
- **Cross-platform hygiene.** Code builds and runs on Windows, Linux, and macOS *(experimental)*. Isolate platform differences in small dedicated helper functions rather than inline `#ifdef Q_OS_*` blocks inside long functions. Build paths with `QDir` / `QFileInfo`, never string concatenation with slashes.

---

## Submitting Changes

- **One purpose per PR.** Keep bug fixes, features, refactors, and formatting in separate changes. Do not edit untouched lines.
- **One public surface.** When adding a Local API command, update the server, `capabilities`, the Python client, and `ScopeOneMcpServer` in the same change.
- **Review generated/scripted edits carefully.** Code from scripts, find-and-replace, or AI tools can compile and still be wrong; read every line and run it yourself.
- **New dependencies.** Require a clear justification that the standard library, Qt, OpenCV, and existing deps cannot meet, a compatible license, and a pinned version in [`vcpkg.json`](vcpkg.json).
- **Minimum Qt version.** ScopeOne supports **Qt 6.8+**; do not use APIs added after 6.8 without first discussing raising the minimum in an issue.

### Pre-PR Checklist

- [ ] Built all touched components (Core, drivers, application, and every consumer of modified headers) with no new warnings.
- [ ] Ran and verified behavior in ScopeOne using a relevant configuration (e.g., demo configs in [`config/`](config/) require no hardware) and described what was tested in the PR.
- [ ] Updated Local API, `capabilities`, Python client, and MCP server together (if adding/changing an API command).
- [ ] Removed any `qDebug`, dead code, or unintended formatting diffs.

---

## Versioning

- **Core (`MAJOR.MINOR.YYMMDD`).** `MAJOR.MINOR` comes from [`VERSION`](VERSION); the last segment is the commit date. Bump `MINOR` whenever a public SDK header changes. ScopeOne loads a driver only when its Core `MAJOR.MINOR` matches, and drivers additionally declare their own `scopeOneApi` contract version.
- **Dependencies.** `vcpkg` packages are pinned to exact versions and upgraded deliberately together. The Python packages declare only lower bounds (e.g., `Python >= 3.11`, `numpy >= 1.26`) so they install cleanly into existing environments.
- **Data formats.** Documents and files carry a `schemaVersion`. Format changes bump it, and mismatched versions are rejected with a clear error rather than silently routed through legacy compatibility paths.

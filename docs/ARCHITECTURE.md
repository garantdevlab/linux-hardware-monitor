# Architecture

Linux Hardware Monitor is a C++20 desktop application built with Qt 6 Widgets. It reads hardware sensors as a regular user. See [advanced telemetry](ADVANCED-TELEMETRY.md) for the helpers and the extra permissions their sources require.

## Project structure

- `src/main.cpp` creates QApplication and reports unexpected startup failures.
- `src/app/` manages the window lifecycle, the event loop, and standard Qt logging to stderr.
- `src/core/` defines reading types and typed application configuration.
- `src/sensors/` contains the source interface, the background polling manager, and the libsensors backend.
- `src/models/` contains the source SensorTreeModel and the SensorPanelModel projections.
- `src/ui/` contains the window, SensorPanelLayout, the shared SensorTreeView, layout metrics, and SensorItemDelegate.

## Reading identity, state, and polling

`SensorId` stores the source, component, channel, and quantity. LibSensorsSource derives its key from the local hardware topology and the original feature name. Hardware changes may require remapping.

Physical groups follow the local hardware topology and use available device metadata for their titles. Group and subgroup expansion states persist across launches. Tooltips retain the original channel names.

`SensorReading` uses `std::optional<double>` and preserves measured zeros. The acquisition timestamp is stored separately from UI updates. Reading states are Fresh, Stale, Unavailable, and Error. Metadata retains the name, component, source, original designation, and both the original and normalized units. A reading becomes stale after three of its source's active polling intervals. Session statistics are held in memory and include new, finite Fresh readings.

The manager calls `discover()` and `read()` in a worker thread dedicated to each source. In normal operation, libsensors is registered. SMART utilities and the NVML and libudev libraries are not build dependencies.

## Table rendering

The five QTreeView instances are created once. Each panel has its own projection of a shared SensorTreeModel. The item delegate caches nine compact type indicators and draws cells without individual widgets.

## Sensor placement

The shared `SensorModelCoordinator` model defines the table sections and their order. For unambiguous readings, the physical component and measurement type are sufficient. For other readings, the source specifies placement through `SensorPlacement` and an existing `SensorDisplayGroup`. For example, core voltage requests belong in `CoreVid`, power rail readings and PPT/TDC/EDC budgets in `RailPower`, and the memory controller clock in `MemoryController` under RAM. When adding a profile, choose existing categories based on what the readings represent. Sensor identifiers refer to channels independently of their position in the table.

## Hardware qualification

Standard Linux sources such as hwmon expose readings supplied by the running kernel and drivers. Board-specific providers can require an exact CPU, board, firmware, driver or kernel match. The [profile schema](../hardware-profiles/schema/README.md) describes matching, transport and qualification. The [hardware acceptance record](../packaging/universal/HARDWARE-ACCEPTANCE.md) describes the systems exercised on physical hardware.

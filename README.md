# Linux Hardware Monitor

I started Linux Hardware Monitor for my own Linux systems because I wanted a detailed sensor view like the one I was used to in HWiNFO on Windows. I developed it with assistance from AI coding agents, including OpenAI Codex.

Linux Hardware Monitor is a desktop application built with C++20 and Qt 6 Widgets. On a standard launch, it reads available hwmon sensors through libsensors and distributes the tree of physical devices and measurement types across the visible panels. The table shows current readings and session minimums, maximums, and averages.

## Features

### Sensor tables

Browse readings grouped by device and measurement type. Arrange the sensor tree across one, two, or three side-by-side panels. Each table has up to five columns for the sensor name, current value, session minimum, maximum, and average. Column widths can be adjusted independently in each panel.

| Sensor table | Multi-panel sensor view |
| --- | --- |
| [![Linux Hardware Monitor sensor table](docs/screenshots/preview01.png)](docs/screenshots/preview01.png) | [![Another view of the Linux Hardware Monitor sensor table](docs/screenshots/preview02.png)](docs/screenshots/preview02.png) |

### Monitoring dashboard

Add up to **24 readings** as resizable tiles. Display them as numbers, line charts, bars, speedometer-style gauges, circular indicators, or heat maps where supported. Keep the dashboard visible on a second monitor to follow temperatures, clock speeds, and other readings while you work or play.

| Monitoring dashboard | Tile visualizations |
| --- | --- |
| [![Linux Hardware Monitor dashboard](docs/screenshots/preview03.png)](docs/screenshots/preview03.png) | [![Monitoring dashboard with another tile layout](docs/screenshots/preview04.png)](docs/screenshots/preview04.png) |

### Appearance and languages

Choose a theme and adjust font size, table density, row striping, highlighting, and icons. Set tile sizes, colors, display ranges, and layouts to suit your screen.

The interface is available in **English, Russian, German, French, Spanish, Simplified Chinese, and Arabic**. Arabic uses a right-to-left layout.

### Diagnostics and sensor limits

Inspect available sensor sources and investigate missing readings. Save a diagnostic snapshot, record a diagnostic session, or run the built-in CPU self-test.

Set your own warning thresholds for individual readings. Tile display ranges can be configured independently of warning thresholds.

<details>
<summary>Interface settings and sensor behavior</summary>

#### Compact sensor table

On the tested system, the table uses the system font at 9 pt by default, with 18 logical pixel rows and 23 logical pixel headers. Heights are derived from font metrics and grow with the font size. Qt handles scaling to physical pixels. OpenType `tnum` is enabled when the font supports tabular figures. The item delegate caches nine compact type indicators. Cells are drawn without individual widgets.

Numbers are right-aligned and names are left-aligned. All five columns can be resized independently in each panel. The name column initially adapts to the window width. After manual resizing, widths are saved and changes in readings do not widen the columns. Truncated text displays an ellipsis, and the full text is available in a tooltip.

Reading states have distinct text styles. Fresh readings use regular text. Stale readings use `[~]` and italics. Unavailable readings show `—`. Errors show `! Error` in bold. A measured `0 RPM` remains zero. Selection uses the Qt palette. Hover updates only the previously and currently hovered rows and resets on scrolling or expansion.

#### Window layout

The toolbar buttons `1 | 2 | 3` immediately change the number of visible tables. Dividers are draggable, and visible panels stay open. The panels share the width equally the first time a layout is selected. When switching 2→1→2 or 3→1→3, the previous sizes for that layout are restored and QSplitter scales them to the available space. Clicking the active layout button leaves its sizes as set.

The three QTreeView instances are created once. Each panel has its own projection of a shared SensorTreeModel. Hidden panels retain their headers and column widths. If a panel is too narrow, its table scrolls horizontally so the remaining columns are accessible. The window can stay narrower than the combined width of all columns.

Panels are filled from left to right in source order. Continuation headers repeat the group hierarchy, and each sensor occupies one row. Clicking any instance of a group header controls that group's expansion in every panel. If the list exceeds the window height, the last panel scrolls through the remaining rows.

#### Application settings

Choose the interface language on the first settings tab. English is the default. Available languages are English, Русский, Deutsch, Français, Español, 简体中文, and العربية. Confirm the selection to apply it while the window is open and keep it across restarts. Arabic enables a right-to-left layout, and the other languages use left-to-right layout. Number formatting follows the system locale independently of the interface language. JSON formatting and CLI arguments remain language-independent. The catalogs cover the interface and command-line messages. Editable catalogs live in `translations/`. The `update_translations` target refreshes the list of strings, and the build embeds the compiled catalogs.

The toolbar gear opens the **General**, **Monitoring**, and **Interface** tabs. **Apply** saves all pending changes and leaves the dialog open. **OK** also closes the dialog. **Cancel** discards edits made since the last confirmation. The defaults button loads factory settings into the draft for the entire application, including the default set of up to ten built-in monitoring tiles and their visualizations. Confirming that reset with **Apply** or **OK** also resets tile sizes, colors, scales, charts, thresholds, table and window layout, statistics, and history. Saved user verifications and previously exported files are preserved. Before confirmation, **Cancel** dismisses the reset. If initial discovery is still running, default tiles are selected once discovery finishes.

Panel count, density, font size, alternating rows, highlighting, and icons update immediately. The main polling interval defaults to 2000 ms. Changing it takes effect after **Apply** or **OK** for libsensors, NVML, system telemetry, disk and network activity, and SMU in normal operation. RAPL, VID, and SMART keep their own intervals. Tile values and new history entries follow the underlying source. Smooth animations and the chart's moving time axis run independently of sensor polling. Slow sources use a 10-second interval. The statistics reset button on the **Monitoring** tab clears the minimum, maximum, and average immediately while preserving current readings and pending settings. Confirmed settings and the `1 | 2 | 3` selection are saved through QSettings in `$XDG_CONFIG_HOME/GarantDevLab/LinuxHardwareMonitor.ini`. `$XDG_CONFIG_HOME` defaults to `~/.config`.

Closing the application saves the window size, maximized state, proportions for the two- and three-panel layouts, manually adjusted columns, and collapsed groups identified by stable keys. On Wayland, the compositor controls window placement. To start minimized, use the settings option or pass `--start-minimized` to the executable.

The startup toggle manages `io.garantdevlab.LinuxHardwareMonitor.desktop` in the user's `$XDG_CONFIG_HOME/autostart` directory. The entry launches the current executable. If you move the build, confirm the startup setting again to update the path.

#### Project structure and behavior

- `src/main.cpp` creates QApplication and reports unexpected startup failures.
- `src/app/` manages the window lifecycle, the event loop, and standard Qt logging to stderr.
- `src/core/` defines reading types and typed application configuration.
- `src/sensors/` contains the source interface, the background polling manager, and the libsensors backend.
- `src/models/` contains the source SensorTreeModel and the SensorPanelModel projections.
- `src/ui/` contains the window, SensorPanelLayout, the shared SensorTreeView, layout metrics, and SensorItemDelegate.

`SensorId` stores the source, component, channel, and quantity. LibSensorsSource derives its key from the local hardware topology and the original feature name. Hardware changes may require remapping.

Physical groups follow the local hardware topology and use available device metadata for their titles. Group and subgroup expansion states persist across launches. Tooltips retain the original channel names.

`SensorReading` uses `std::optional<double>` and preserves measured zeros. The acquisition timestamp is stored separately from UI updates. Reading states are Fresh, Stale, Unavailable, and Error. Metadata retains the name, component, source, original designation, and both the original and normalized units. A reading becomes stale after three of its source's active polling intervals. Session statistics are held in memory and include new, finite Fresh readings.

The manager calls `discover()` and `read()` in a worker thread dedicated to each source. In normal operation, libsensors is registered. SMART utilities and the NVML and libudev libraries are not build dependencies.

The application reads sensor values as a regular user and provides no hardware controls. Root privileges are unnecessary for running the application.

#### Default monitoring tiles for new profiles

A new profile gets up to ten standard tiles once, after initial discovery and the first source readings. The default selection covers CPU temperature and utilization, a core-clock overview heat map, RAM, system drive temperature and I/O, temperature for an already active GPU, and receive and transmit rates for the primary network interface. If those readings are unavailable, the application may substitute available RAM, system drive utilization, or utilization for an already active GPU. The resulting layout may contain fewer than ten tiles. Fresh zero readings are valid. When the physical root drive or primary network interface cannot be identified unambiguously, the corresponding readings are skipped. The selection process uses no additional sources, Polkit prompts, or GPU wake-ups.

The selected readings and visualizations are saved with a flag marking setup complete. Existing profiles are left as configured, including intentionally empty profiles. Clearing the layout or changing the interface language does not restore the initial tiles. An open settings dialog defers automatic selection. Applying its current list, even an empty one, confirms the user's layout. Canceling lets initial selection finish. The chosen startup page remains as configured.

#### Sensor placement

The shared `SensorModelCoordinator` model defines the table sections and their order. For unambiguous readings, the physical component and measurement type are sufficient. For other readings, the source specifies placement through `SensorPlacement` and an existing `SensorDisplayGroup`. For example, core voltage requests belong in `CoreVid`, power rail readings and PPT/TDC/EDC budgets in `RailPower`, and the memory controller clock in `MemoryController` under RAM. When adding a profile, choose existing categories based on what the readings represent. Sensor identifiers refer to channels independently of their position in the table.

</details>

## Build and run

The build requires a C++20 compiler, CMake 3.21 or newer, Ninja, Qt 6 Widgets, Qt 6 SVG (`qt6-svg-dev` on Ubuntu), Qt 6 LinguistTools, and the libsensors development headers (`libsensors-dev` on Ubuntu). The project was tested on Ubuntu 26.04.1 with GCC 15.2.0, CMake 4.2.3, Ninja 1.13.2, Qt 6.10.2, and libsensors 3.6.2.

Run the following commands from the project root as a regular user.

```bash
cmake -S . -B build/debug -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build build/debug
./build/debug/linux-hw-monitor
```

Qt selects the platform automatically in the current Wayland session. To select Wayland explicitly for testing, run the following command.

```bash
QT_QPA_PLATFORM=wayland ./build/debug/linux-hw-monitor
```

For a Release build, run the following commands.

```bash
cmake -S . -B build/release -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build/release
./build/release/linux-hw-monitor
```

In Qt Creator, open `CMakeLists.txt`, select an existing Qt 6 Desktop kit, and choose a build directory. The project requires neither qmake nor Qt Designer.

<details>
<summary>Public source tree and release materials</summary>

Version 0.2.0-1 includes the application, system and diagnostic helpers, module sources, DKMS, patches, build recipes, and third-party notices. Internal regression tests, QtTest, fixtures, test data generators, reference data, research scripts, and reports are kept outside the public tree. The application can be built without them. The **CPU self-test**, diagnostic recording, and opening external archives remain available in the application. See [recording and CPU self-test](docs/diagnostics/diagnostic-session/README.md) and [external archives](packaging/universal/REPLAY.md).

Pinned third-party source archives and their original notices are kept intact, including any upstream tests they contain. See [release source materials](docs/legal/RELEASE-MATERIALS.md).

</details>

### Optional RAPL helper

Enable CPU package power readings and, where supported, physical core power readings.

<details>
<summary>Setup instructions and compatibility</summary>

On Ubuntu, you can build an installable package from the Release build. It includes the monitor, the RAPL helper, systemd units, and a PolicyKit action.

```bash
cmake -S . -B build/release -DCMAKE_BUILD_TYPE=Release
cmake --build build/release --target lhm-deb
sudo apt install ./build/release/garantdevlab-linux-hw-monitor_0.2.0-1_amd64.deb
```

The `lhm_release_version` setting in `CMakeLists.txt` defines the full release version. It is used in the About dialog, `--version` output, diagnostic JSON, and package metadata. Changing the setting also updates the version in an existing CMake build directory.

To build the universal package with modules for the tested kernels, follow the [packaging instructions](packaging/universal/README.md). Run the following command from the packager's `output` directory.

```bash
sudo apt install ./garantdevlab-linux-hw-monitor-universal_0.2.0-1_amd64.deb
```

See [tested configurations and LHM versions](packaging/universal/HARDWARE-ACCEPTANCE.md#tested-configurations).

On first installation through `sudo apt install`, the package configures the ATA helper for the account that invoked `sudo`. Its socket uses mode `0600`. Any previously configured access is preserved. The monitor reads SATA SMART when it queries a supported drive.

Open Linux Hardware Monitor from the application menu as a regular user. Click the button to enable CPU power measurement and confirm in the system dialog. You can also defer setup and enable the helper later from the **General** settings tab. After successful setup, systemd starts the socket immediately and at boot. The monitor checks IPC and displays the number of domains it can read. Changing the account already assigned to the helper requires administrator privileges.

A standard CMake installation includes the GUI, the RDPRU probe, and the built-in graphics diagnostic test. Building the graphics test requires EGL and GLES headers (`libegl-dev` and `libgles-dev` on Ubuntu). The graphics stage reports that it is unavailable when those headers are missing. To stage the RAPL helper as a separate system component, specify `rapl-helper` explicitly. The helper reports CPU package power and, on a supported PMU, physical core power.

```bash
cmake --build build/release --target lhm-rapl-helper
stage=$(mktemp -d)
DESTDIR="$stage" cmake --install build/release --prefix /usr --component rapl-helper
```

These commands create a staging directory without starting systemd. Socket activation requires an administrator to select a UID and enable the socket separately.

</details>

### Optional ATA SMART helper

Read temperatures, lifetime I/O totals, and supported SMART counters from SATA drives.

<details>
<summary>Setup instructions and compatibility</summary>

The helper reads temperature, ATA Device Statistics, and raw SMART counters from confirmed SATA models. It updates temperature every 10 seconds and accumulated totals once a minute. When direct temperature measurement is unavailable, the application shows the last available UDisks2 snapshot. The application connects to the helper through a system socket that is accessible to one administrator-selected UID.

On the SSDPR-CL100-960-G3 with SBFMLA.5 firmware and the KINGSTON SA400S37120G with SBFKB1D1 firmware, the full `LHM-ATA-3` protocol snapshot includes two NAND defective-block counters from SMART attribute 170. They update once a minute. Older helpers still report temperatures and totals. The new counters require an updated helper binary.

Build the helper and stage its system files from the project root as a regular user.

```bash
cmake --build build/release --target lhm-ata-smart
ata_stage=$(mktemp -d)
DESTDIR="$ata_stage" cmake --install build/release --prefix /usr --component ata-smart-helper
```

The following commands install the staged files and authorize the current user to query the helper. Run them from that user's session with `sudo` access.

```bash
ata_uid=$(id -u)
sudo install -D -m 0755 "$ata_stage/usr/libexec/linux-hw-monitor/lhm-ata-smart" /usr/libexec/linux-hw-monitor/lhm-ata-smart
sudo install -D -m 0644 "$ata_stage/usr/lib/systemd/system/lhm-ata-smart.socket" /usr/lib/systemd/system/lhm-ata-smart.socket
sudo install -D -m 0644 "$ata_stage/usr/lib/systemd/system/lhm-ata-smart@.service" /usr/lib/systemd/system/lhm-ata-smart@.service
sudo install -d -m 0755 /etc/systemd/system/lhm-ata-smart.socket.d
printf '[Socket]\nSocketUser=%s\n' "$ata_uid" | sudo tee /etc/systemd/system/lhm-ata-smart.socket.d/10-authorized-uid.conf >/dev/null
sudo systemctl daemon-reload
sudo systemctl enable --now lhm-ata-smart.socket
```

After changing `SocketUser`, run `sudo systemctl restart lhm-ata-smart.socket`. To disable polling, run `sudo systemctl disable --now lhm-ata-smart.socket`. If systemd limits repeated activations, use `sudo systemctl restart lhm-ata-smart.socket` to restore the socket.

</details>

### UMC timings snapshot at boot

Capture a memory timings snapshot at boot on the tested Ryzen 9 5950X and B550 configuration.

<details>
<summary>Setup instructions and compatibility</summary>

The optional `lhm-umc-snapshot.service` is intended for the tested profile with a Ryzen 9 5950X, a B550 AORUS PRO V2 with F18 firmware, DDR4-3600, and the Ubuntu `7.0.0-43.43-generic` kernel. It runs the validated collector once per boot before the display manager starts. The collector loads the probe for the duration of the read, unloads it, and publishes `/run/lhm-umc/timings-v3` with the boot ID. The GUI retrieves the snapshot through the system RAPL helper using the user's UID. If the window was already open when the service was installed, reopen it.

For the universal package, use the [packaging recipe](packaging/universal/README.md). It builds the shipped modules and includes the services. The following example is for building the probe separately on the tested kernel listed above.

```bash
stage=$(mktemp -d)
cp packaging/umc/{Makefile,lhm_umc_word_probe.c,snapshot.h} "$stage/"
make -C "/lib/modules/$(uname -r)/build" M="$stage" W=1 modules
sha256sum "$stage/lhm_umc_word_probe.ko" packaging/umc/collect.py
```

Keep the resulting checksums with your build settings. To install the probe separately, an administrator installs the files in the system directories and enables the service.

```bash
sudo install -D -m 0644 packaging/umc/collect.py /usr/local/libexec/linux-hw-monitor/umc/collect.py
sudo install -D -m 0644 "$stage/lhm_umc_word_probe.ko" /usr/local/libexec/linux-hw-monitor/umc/lhm_umc_word_probe.ko
sudo install -D -m 0644 packaging/systemd/lhm-umc-snapshot.service /etc/systemd/system/lhm-umc-snapshot.service
sudo systemctl daemon-reload
sudo systemctl enable --now lhm-umc-snapshot.service
systemctl status lhm-umc-snapshot.service
journalctl -b -u lhm-umc-snapshot.service
```

The service skips other kernels and checks the exact hardware profile before reading. The probe is an unsigned, out-of-tree module. Loading it may set kernel taint flags until reboot. To stop collection and remove the current boot's snapshot, run `sudo systemctl disable --now lhm-umc-snapshot.service`.

</details>

### Core VID and effective VID

Enable periodic core VID and effective VID snapshots on the tested Ryzen 9 5950X and B550 configuration.

<details>
<summary>Setup instructions and compatibility</summary>

The `lhm-cpu-vid.service` is intended for the Ryzen 9 5950X, B550 AORUS PRO V2, and F18 firmware on `7.0.0-43-generic`. It publishes a snapshot once a second. For core VID, the collector reads `0xC0010293` from the first SMT thread. A separate module reads effective VID from `0x5A050` through `amd_smn_read`. The GUI reads the snapshot at `/run/lhm-cpu-vid/frame.json`.

```bash
vid_build=$(mktemp -d)
cp packaging/vid/{Makefile,lhm_cpu_vid.c} "$vid_build/"
make -C "/lib/modules/$(uname -r)/build" M="$vid_build" W=1 modules
sudo install -D -m 0644 "$vid_build/lhm_cpu_vid.ko" "/lib/modules/$(uname -r)/updates/lhm/lhm_cpu_vid.ko"
sudo install -D -m 0644 packaging/vid/collect.py /usr/local/libexec/linux-hw-monitor/vid/collect.py
sudo install -D -m 0644 packaging/vid/lhm-cpu-vid.conf /etc/modules-load.d/lhm-cpu-vid.conf
sudo install -D -m 0644 packaging/systemd/lhm-cpu-vid.service /etc/systemd/system/lhm-cpu-vid.service
sudo depmod -a
sudo modprobe msr
sudo modprobe lhm_cpu_vid
sudo systemctl daemon-reload
sudo systemctl enable --now lhm-cpu-vid.service
```

To stop polling, run `sudo systemctl disable --now lhm-cpu-vid.service`. A disabled service produces no snapshot, even if the module is loaded.

</details>

### CPU base clock (BCLK)

Update the collector that provides CPU base clock readings on the tested Ryzen 9 5950X and B550 configuration.

<details>
<summary>Setup instructions and compatibility</summary>

On the tested system, `lhm-rsmu.service` reads four FCH registers at the start of a session and after resuming from sleep. The BCLK row uses the configured reference frequency for `RefClk Mode=0`. Snapshots without FCH data display a dash for BCLK. FCLK and UCLK come from the PM Table in MHz.

To update an installed service on a Ryzen 9 5950X with a B550 AORUS PRO V2, F18 firmware, and the `7.0.0-43-generic` kernel, build and install the helper, collector, and unit file.

```bash
cmake --build build/debug --target lhm-fch-read
sudo install -D -m 0755 build/debug/lhm-fch-read /usr/local/libexec/linux-hw-monitor/rsmu/lhm-fch-read
sudo install -D -m 0644 packaging/rsmu/collect.py /usr/local/libexec/linux-hw-monitor/rsmu/collect.py
sudo install -D -m 0644 packaging/systemd/lhm-rsmu.service /etc/systemd/system/lhm-rsmu.service
sudo systemctl daemon-reload
sudo systemctl restart lhm-rsmu.service
```

The unit grants the collector read access to `/dev/mem`, and the helper maps one FCH page in read-only mode. The application obtains the register values from the existing service snapshot.

</details>

## Licensing

Garant DevLab's original Linux Hardware Monitor code is released under the [MIT license](LICENSE), copyright © 2026 Garant DevLab. The license covers the project's own application code, helpers, scripts, profiles, and documentation, with separate terms applying to material that has its own licenses and notices.

The 42 image files in the [complete inventory](docs/legal/RESOURCES.json) (33 original works and 9 derivative PNGs) are licensed separately under [CC BY 4.0](https://creativecommons.org/licenses/by/4.0/), with attribution to **Garant DevLab**. The 31 existing icons retain their **Generated with ChatGPT** attribution. The author supplied the finished application icon and splash artwork. See the [resource notice](docs/legal/RESOURCES-NOTICE.md) for the exact scope, attribution requirements, and full license text.

Third-party code, modules, libraries, and translations retain their original licenses and notices. See the [component registry](docs/legal/COMPONENTS.json) and [third-party notices](docs/legal/NOTICES.md) for the terms that apply to each component.

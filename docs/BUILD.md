# Build and run from source

The build requires a C++20 compiler, CMake 3.21 or newer, Ninja, Qt 6 Core, Concurrent, D-Bus, Widgets, SVG (`qt6-svg-dev` on Ubuntu), and LinguistTools, plus the libsensors development headers (`libsensors-dev` on Ubuntu). The project was tested on Ubuntu 26.04.1 with GCC 15.2.0, CMake 4.2.3, Ninja 1.13.2, Qt 6.10.2, and libsensors 3.6.2.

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

## Translation catalogs

The catalogs cover the interface and command-line messages. Edit the catalogs in [translations](../translations/). The `update_translations` target refreshes the list of strings, and the build embeds the compiled catalogs.

## Public source tree and release materials

Version 0.2.0-1 includes the application, system and diagnostic helpers, module sources, DKMS, patches, build recipes, and third-party notices. Internal regression tests, QtTest, fixtures, test data generators, reference data, research scripts, and reports are kept outside the public tree. The application can be built without them. The **CPU self-test**, diagnostic recording, and opening external archives remain available in the application. See [recording and CPU self-test](diagnostics/diagnostic-session/README.md) and [external archives](../packaging/universal/REPLAY.md).

Pinned third-party source archives and their original notices are kept intact, including any upstream tests they contain. See [release source materials](legal/RELEASE-MATERIALS.md).

## Build an Ubuntu package

On Ubuntu, you can build an installable package from the Release build. It includes the monitor, the RAPL helper, systemd units, and a PolicyKit action.

```bash
cmake -S . -B build/release -DCMAKE_BUILD_TYPE=Release
cmake --build build/release --target lhm-deb
sudo apt install ./build/release/garantdevlab-linux-hw-monitor_0.2.0-1_amd64.deb
```

The `lhm_release_version` setting in `CMakeLists.txt` defines the full release version. It is used in the About dialog, `--version` output, diagnostic JSON, and package metadata. Changing the setting also updates the version in an existing CMake build directory.

To build the universal package with modules for the tested kernels, follow the [packaging instructions](../packaging/universal/README.md). Run the following command from the packager's `output` directory.

```bash
sudo apt install ./garantdevlab-linux-hw-monitor-universal_0.2.0-1_amd64.deb
```

See [tested configurations and LHM versions](../packaging/universal/HARDWARE-ACCEPTANCE.md#tested-configurations).

## Standard CMake installation

A standard CMake installation includes the GUI, the RDPRU probe, and the built-in graphics diagnostic test. Building the graphics test requires EGL and GLES headers (`libegl-dev` and `libgles-dev` on Ubuntu). The graphics stage reports that it is unavailable when those headers are missing. See [advanced telemetry](ADVANCED-TELEMETRY.md#rapl-cpu-power) for separate helper staging.

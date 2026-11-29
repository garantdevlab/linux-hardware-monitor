# Linux Hardware Monitor

Free, open-source hardware monitoring for Linux, inspired by HWiNFO.

[![Latest GitHub release](https://img.shields.io/github/v/release/garantdevlab/linux-hardware-monitor?label=release)](https://github.com/garantdevlab/linux-hardware-monitor/releases/latest)
[![License](https://img.shields.io/github/license/garantdevlab/linux-hardware-monitor)](LICENSE)
[![Platform: Linux](https://img.shields.io/badge/platform-Linux-blue)](#hardware-compatibility)

After switching from Windows to Linux, I missed the detailed sensor view I used in HWiNFO. I wanted to see what my hardware was doing in one desktop window, with enough detail to investigate a reading and a simpler view for the handful of sensors I check regularly. I started Linux Hardware Monitor for my own systems with those two uses in mind.

**[Download latest release](https://github.com/garantdevlab/linux-hardware-monitor/releases/latest)**

<a href="docs/screenshots/sensors-dark.png"><img src="docs/screenshots/sensors-dark.png" width="100%" alt="Dark three-panel sensor table with current, minimum, maximum, and average readings"></a>

## Download

**[Latest stable release](https://github.com/garantdevlab/linux-hardware-monitor/releases/latest)** · **[Download the 0.2.0-1 DEB for amd64](https://github.com/garantdevlab/linux-hardware-monitor/releases/download/v0.2.0/garantdevlab-linux-hw-monitor-universal_0.2.0-1_amd64.deb)**

The DEB targets amd64 (64-bit x86). Ubuntu 26.04.1 LTS is the documented test environment. Compatibility also depends on the distribution's runtime packages, including systemd, Polkit, and Qt 6 Core 6.10.2 or later. APT resolves dependencies from your configured repositories.

Run the following command from the directory containing the downloaded file.

> **Before installing:** Linux Hardware Monitor uses privileged helpers for some advanced sensor readings. On specific hardware configurations, installation may also configure system services and install additional or modified kernel modules. Please review [Safety and permissions](#safety-and-permissions) and the [runtime and rollback documentation](packaging/universal/RUNTIME.md).

```bash
sudo apt install ./garantdevlab-linux-hw-monitor-universal_0.2.0-1_amd64.deb
```

Then open **Linux Hardware Monitor** from your application menu as your usual desktop user.

## Features

- **Hardware readings** — Browse detailed CPU, GPU, memory, motherboard, storage, and network readings, grouped by device and measurement type.
- **Sensor tables** — See the current reading and its session minimum, maximum, and average. Arrange the sensor table across up to five panels and resize columns independently.
- **Monitoring dashboard** — Track favorite sensors with live line charts, bars, gauges, or heat maps where supported.
- **Appearance and thresholds** — Adjust themes, fonts, row density, highlighting, and icons. Set tile colors, display ranges, and warning thresholds.
- **Hardware diagnostics** — Inspect sensor sources, export a diagnostic snapshot, record a diagnostic session, or run the built-in CPU self-test.
- **Interface languages** — Use the interface in English, Russian, German, French, Spanish, Simplified Chinese, or Arabic, with right-to-left layout for Arabic.

## Screenshots

### Monitoring dashboard

<a href="docs/screenshots/dashboard-dark.png"><img src="docs/screenshots/dashboard-dark.png" width="100%" alt="Dark monitoring dashboard with gauges, disk and network charts, and a CPU core-clock heat map"></a>

Customize the dashboard with live charts, gauges, and heat maps for the readings you want to follow.

### Visualization options

<a href="docs/screenshots/dashboard-visualizations.png"><img src="docs/screenshots/dashboard-visualizations.png" width="100%" alt="Custom dashboard with numerical readings, live disk and network charts, indicator bars, a CPU temperature gauge, circular indicators, and a core-clock heat map"></a>

Choose from numerical readings, live charts, bars, gauges, circular indicators, and heat maps to build your own monitoring dashboard.

### More screenshots

| Sensor table | Monitoring dashboard |
| --- | --- |
| [![Light sensor table with CPU, storage, and GPU readings](docs/screenshots/sensors-light.png)](docs/screenshots/sensors-light.png) | [![Light dashboard with CPU, memory, disk, and network tiles](docs/screenshots/dashboard-light.png)](docs/screenshots/dashboard-light.png) |
| Detailed readings in the light theme. | Favorite readings in the light theme. |
| [![Appearance settings with controls for panel count and table density](docs/screenshots/settings-appearance.png)](docs/screenshots/settings-appearance.png) | [![Diagnostics settings with advanced hardware checks selected](docs/screenshots/settings-diagnostics.png)](docs/screenshots/settings-diagnostics.png) |
| Table layout, icons, and display options. | Diagnostic reports, sensor recording, and hardware checks. |

[View all screenshots →](docs/SCREENSHOTS.md)

## Hardware compatibility

The hardware acceptance record covers these Ubuntu 26.04.1 LTS systems with a 0.2.0-1 build. It records a different package checksum from the current GitHub download. [Hardware acceptance record](packaging/universal/HARDWARE-ACCEPTANCE.md#tested-configurations)

- AMD Ryzen 9 5950X with NVIDIA GeForce RTX 4080
- AMD Ryzen 7 4800H with AMD Radeon integrated graphics and NVIDIA GeForce RTX 3050 Laptop GPU
- AMD Ryzen 7 2700X with NVIDIA GeForce GTX 1080 Ti

Standard Linux sensor interfaces can also expose readings on other hardware. Advanced readings depend on the CPU, board, firmware, kernel, drivers, and matching hardware profiles.

## Safety and permissions

The desktop app runs without root. Privileged helpers and Polkit cover tasks such as CPU power measurement and disk health queries. Installation can configure an ATA SMART socket for the invoking user and enable or start hardware-specific systemd units on matching systems.

On the ASUS G713IC with BIOS G713IC.329 and Ubuntu kernel 7.0.0-43.43, installation can stage a patched AMDGPU module and update the initramfs. Activation may require Secure Boot MOK enrollment and a reboot. Renoir memory timings can require a DKMS build with matching kernel headers. Some manually loaded probes are unsigned and may taint the kernel. [Installed components and rollback](packaging/universal/RUNTIME.md)

Some AMD telemetry, including Renoir TDC and Zen+ SMU readings, is experimental. [Advanced telemetry](docs/ADVANCED-TELEMETRY.md)

## Help improve hardware support

Report bugs or missing sensors in [GitHub Issues](https://github.com/garantdevlab/linux-hardware-monitor/issues). Share new hardware configurations and ask questions in [GitHub Discussions](https://github.com/garantdevlab/linux-hardware-monitor/discussions).

Include your CPU, board or laptop model, GPU, distribution, kernel, and driver versions. A diagnostic report helps trace missing readings to their sensor sources. Review reports, logs, and archive attachments for serial numbers, hostnames, and other identifying details before posting them publicly.

## Documentation

- [User guide](docs/USER-GUIDE.md)
- [Build and run from source](docs/BUILD.md)
- [Advanced telemetry and helper setup](docs/ADVANCED-TELEMETRY.md)
- [Architecture and hardware profiles](docs/ARCHITECTURE.md)
- [Diagnostic recording and CPU self-test](docs/diagnostics/diagnostic-session/README.md)
- [Release licensing and accompanying sources](docs/legal/RELEASE-MATERIALS.md)

## About the project

Linux Hardware Monitor is an independent project by Garant DevLab. I develop it with assistance from AI coding tools, including OpenAI Codex, and test on physical hardware.

## License

Garant DevLab’s original code, helpers, scripts, profiles, and documentation are under the [MIT license](LICENSE), copyright © 2026 Garant DevLab. Third-party components retain their own license terms. [Component registry](docs/legal/COMPONENTS.json) · [Third-party notices](docs/legal/NOTICES.md)

The 42 inventoried images (33 original works and nine derivatives) are licensed separately under [CC BY 4.0](https://creativecommons.org/licenses/by/4.0/) with attribution to Garant DevLab. The original 31 icons retain the **Generated with ChatGPT** attribution. The author supplied the application icon and splash artwork. [Image inventory](docs/legal/RESOURCES.json) · [Resource notice](docs/legal/RESOURCES-NOTICE.md)

# Advanced telemetry

Run the application as a regular user. It provides no hardware controls. Helpers can install system units, run with elevated permissions, or publish snapshots from kernel modules. Check the [installed components and rollback instructions](../packaging/universal/RUNTIME.md) and [hardware acceptance record](../packaging/universal/HARDWARE-ACCEPTANCE.md#tested-configurations) before enabling a board-specific source. Experimental readings such as Renoir TDC or Zen+ SMU values can have unverified measurement semantics. Where the application gates these readings, they appear only after you enable **Experimental sensors**.

The source-build commands below assume you are in the repository root. See [build instructions](BUILD.md) for the Debug and Release build directories.

## RAPL CPU power

Enable CPU package power readings and, where supported, physical core power readings.

Open Linux Hardware Monitor from the application menu as a regular user. Click the button to enable CPU power measurement and confirm in the system dialog. You can also defer setup and enable the helper later from the **General** settings tab. After successful setup, systemd starts the socket immediately and at boot. The monitor checks IPC and displays the number of domains it can read. Changing the account already assigned to the helper requires administrator privileges.

To stage the RAPL helper as a separate system component, specify `rapl-helper` explicitly. The helper reports CPU package power and, on a supported PMU, physical core power.

```bash
cmake --build build/release --target lhm-rapl-helper
stage=$(mktemp -d)
DESTDIR="$stage" cmake --install build/release --prefix /usr --component rapl-helper
```

These commands create a staging directory without starting systemd. Socket activation requires an administrator to select a UID and enable the socket separately.

## ATA SMART

Read temperatures, lifetime I/O totals, and supported SMART counters from SATA drives.

On an eligible first installation with `sudo apt install`, the package can configure and enable the ATA helper for the invoking account. Its socket uses mode `0600`. Any previously configured access is preserved. The monitor reads SATA SMART when it queries a supported drive.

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

## UMC timings snapshot at boot

Capture a memory timings snapshot at boot on the tested Ryzen 9 5950X and B550 configuration.

The optional `lhm-umc-snapshot.service` is intended for the tested profile with a Ryzen 9 5950X, a B550 AORUS PRO V2 with F18 firmware, DDR4-3600, and Ubuntu kernel build `7.0.0-43.43` (`uname -r` reports `7.0.0-43-generic`). It runs the validated collector once per boot before the display manager starts. The collector loads the probe for the duration of the read, unloads it, and publishes `/run/lhm-umc/timings-v3` with the boot ID. The GUI retrieves the snapshot through the system RAPL helper using the user's UID. If the window was already open when the service was installed, reopen it.

For the universal package, use the [packaging recipe](../packaging/universal/README.md). It builds the shipped modules and includes the services. The following example is for building the probe separately on the tested kernel listed above.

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

## Core VID and effective VID

Enable periodic core VID and effective VID snapshots on the tested Ryzen 9 5950X and B550 configuration.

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

## CPU base clock (BCLK)

Update the collector that provides CPU base clock readings on the tested Ryzen 9 5950X and B550 configuration.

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

# Linux Hardware Monitor — installed components

Linux Hardware Monitor is the Garant DevLab desktop monitor. The package uses
system Qt, libsensors, C/C++ runtime libraries and, where available, the system
GPU driver APIs. It does not bundle Qt or NVIDIA driver libraries.

Start `linux-hw-monitor` in the normal desktop session. Settings control language,
theme, polling, table panels, monitoring tiles and diagnostic/debug actions.
User settings and verification records are kept in the user's normal application
configuration. Diagnostic export and recording are available in the application;
comments/log attachments to verifications have separate export switches.

Optional RAPL, SMART and board-specific operations use the installed helpers and
Polkit policies. Check the relevant unit and the diagnostic report for the actual
source state. A missing driver, unsupported profile or stale sample is not a
measurement of zero. The application remains useful with supported base sources
when an optional component is unavailable.

## Board-specific scope

The prebuilt IT8665/Pinnacle probes target the exact Ubuntu kernels
7.0.0-43-generic and 7.0.0-44-generic and the identities encoded in their source.
Renoir AMDGPU/STAPM is limited to Ubuntu 7.0.0-43.43, ASUS G713IC BIOS G713IC.329
and the qualified Radeon/SMC identity. It is not enabled on unrelated machines.
DKMS UMC source is included for the existing gated Renoir workflow; compilation
on another kernel does not establish support.

The AMDGPU activation tool checks the original vendor module, running build and
board. Its actions are `enable-auto`, `verify-loaded`, `disable`, `verify-stock`
(and explicit signed-module activation). Installation/activation can require
Secure Boot/MOK handling and a reboot into the same qualified kernel. The module
payload is unsigned; local signing uses the included source-built sign-file and
the system libcrypto. Hardware acceptance must verify activation and rollback on
the exact target system before release.

For an existing activation, the tool's rollback is:

```bash
sudo lhm-renoir-amdgpu-overlay disable
```

After rebooting the qualified kernel, use `verify-stock` to check the original
AMDGPU. `verify-loaded` checks a staged overlay after its reboot. Do not infer
successful activation from the presence of a .ko in the package.

See HARDWARE-ACCEPTANCE.md for acceptance scenarios and REPLAY.md for opening
archives. external-inputs.json records the exact external build inputs. The
candidate package contains no embedded test/replay archive.

## Secure Boot enrollment

If activation reports that no trusted local key is available, use the standard
Ubuntu shim/MOK workflow on the target installation. Create the local key with
`sudo update-secureboot-policy --new-key`, import its DER certificate with
`sudo mokutil --import /var/lib/shim-signed/mok/MOK.der`, then complete enrollment
in MokManager during reboot. Keep the private key local. Once the certificate is
trusted, `sudo lhm-renoir-amdgpu-overlay enable-auto` can sign/stage the module;
a further reboot into the same qualified kernel loads it. See the Ubuntu
[Secure Boot documentation](https://documentation.ubuntu.com/security/security-features/platform-protections/secure-boot/).
No such operation is performed by the package build recipe.
# Renoir UMC availability and recovery

The diagnostic report and memory diagnostics distinguish missing running-kernel
headers, a failed/skipped DKMS build, a missing module and inapplicable hardware.
Missing headers do not prevent the application from starting. A previously built
usable module remains usable without headers. Status records are scoped to the
current kernel and boot; a previous boot's failure is not reused as evidence.

For the qualified Ubuntu kernels the exact header packages are:

- `linux-headers-7.0.0-43-generic=7.0.0-43.43`
- `linux-headers-7.0.0-44-generic=7.0.0-44.44`

Install the package matching `uname -r` using the configured distribution
repositories, then run `sudo dkms autoinstall -k "$(uname -r)"` and
`sudo systemctl restart lhm-renoir-umc-snapshot.service`. Check
`systemctl status lhm-renoir-umc-snapshot.service` and export a new diagnostic
report. The enabled service repeats collection on boot. These instructions do
not extend the existing CPU/board/BIOS/kernel compatibility gates.


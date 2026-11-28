# Component notices

This is a local Linux Hardware Monitor candidate prepared by Garant DevLab.
LHM's own code is licensed under the [MIT License](https://spdx.org/licenses/MIT.html),
Copyright (c) 2026 Garant DevLab. The complete grant is in LICENSE at the source
tree root and the installed package documentation root. The 42 inventoried image
files (33 original artworks and nine derivatives) are separately licensed under CC BY 4.0, attributed to Garant DevLab. The original
31 icons were generated with ChatGPT; the application icon and splash were
provided as existing artwork by the author; see [RESOURCES-NOTICE.md](RESOURCES-NOTICE.md). These grants cover LHM-owned
material only. Confirmed third-party licenses, explicitly licensed module
files and their existing notices retain their individual scope.

The [component registry](COMPONENTS.json) distinguishes material included in the
application or modules, external system libraries, and references whose
expressive incorporation has not been established. This package's notices do
not mean that all referenced upstream code was copied or that all release
permissions are resolved.

- [NVIDIA NVML exact header notice](nvidia/NVML-13.2.82-NOTICE.txt), including
  Disclaimer and U.S. Government End Users Notice. The header carries its own
  permission. The go-nvml wrapper is Apache-2.0.
- [Public NVIDIA NvAPI header MIT notice](nvidia/NVIDIA-NVAPI-HEADERS-MIT.txt).
  Its scope does not extend automatically to private ABI or proprietary driver
  libraries.
- [LACT MIT notice](nvidia/LACT-v0.10.1-MIT.txt), retained for documented
  thermals/hotspot/voltage reference use. Historical expressive copying or
  adaptation has not been established; PowerMonitor is not attributed to LACT.
- [pynvraw MIT notice](nvidia/PYNVRAW-REFERENCE-MIT.txt) covers the PowerMonitor ABI
  declarations adapted from [pynvraw revision `9a860c547256cfc6f527bf4be3aeeed27d95fd85`](https://github.com/JustAMan/pynvraw/blob/9a860c547256cfc6f527bf4be3aeeed27d95fd85/src/pynvraw/nvapi_api.py).
  Saved Linux measurements corroborate the channel data and ABI on the tested boards.
- [Embedded Qt translation notice](QT-TRANSLATIONS-NOTICE.md) and
  [resource notice](RESOURCES-NOTICE.md).
- [AMDGPU original source notices](components/kernel/AMDGPU-NOTICES.txt),
  [ryzen_smu GPLv2](components/ryzen_smu/COPYING.upstream), and
  [sign-file notice](components/sign-file/NOTICE.txt).

NVML and private NvAPI are called inside the same process through `dlopen`,
`dlsym` and QueryInterface. The driver libraries are external and are not
bundled. These facts alone establish neither GPL compatibility nor the GPLv3
System Libraries exception. That analysis remains unresolved for the relevant
libraries. No additional NVIDIA linking permission is issued by these files.

The Renoir replay map for PM table 0x00370005 was reconstructed from
public ABI word indices and meanings. It retains the existing frame format,
SensorIds and value checks. Linux gpu_metrics and q0 use separate interfaces.
The reference and remaining measurement gaps are documented in the
[PM reference notices](PM-REFERENCE-NOTICES.md).

The Vermeer live map for PM table 0x00380805 was regenerated from the
published word indices in ryzen_monitor. Its 26 fields were checked against
92 owned Linux frames from a Ryzen 9 5950X. The LHM decoder uses the published
relationship for an estimate of EDC. Existing field identifiers, units and
reader qualifications are retained. The legacy Renoir archive identifier
remains supported for compatibility.

The examined ryzen_monitor C files carry GPLv3-or-later notices. Its root
LICENSE contains AGPLv3. The [PM reference notices](PM-REFERENCE-NOTICES.md)
preserve both terms and describe how the rewrite uses public ABI facts
and the EDC relationship. MIT covers the LHM-owned expression. Separate
historical analyses retain their own provenance questions.

Full relevant license texts are provided with these notices. The
[release materials guide](RELEASE-MATERIALS.md) describes the actual source
materials that must accompany a distributed binary and the difference between
source availability and a mere download recipe.

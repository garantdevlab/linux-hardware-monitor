# Components, preferred sources and notices

This guide maps the 0.1.0-97 package components to retained preferred sources,
patches and build recipes. LHM's own code uses [MIT](../../../LICENSE), and the
42 inventoried image files use [CC BY 4.0](../RESOURCES-NOTICE.md). Existing third-party terms remain
unchanged. NVIDIA/LACT and PM provenance
retain the unresolved questions in [the component registry](../COMPONENTS.json).

## Executable sources and recipes

The payload policy lists 17 ELF paths: eight userspace executables and nine
kernel modules. [payload-policy.json](../../../packaging/universal/payload-policy.json)
defines the installed paths and exact kernel scope. The source mappings below
describe recipes; final binary hashes and per-ELF inventories belong with the
matching external build artifacts and are regenerated after each build.

All binaries use [build.py](../../../packaging/universal/build.py) and the
versioned [inputs.lock.json](../../../packaging/universal/inputs.lock.json).
CMakeLists.txt and compilation/install/removal scripts are part of the
corresponding source. Internal test suites and audit reports are maintained
outside the public source tree.

| Shipped executable | Preferred source / build target |
|---|---|
| `usr/bin/linux-hw-monitor` | `src/`, both PM format JSON resources, icon resources and `translations/lhm_*.ts`; CMake target `linux-hw-monitor` with static internal libraries `lhm_app`, `lhm_smu_pm_table`, `lhm_ata_protocol`, object library `lhm_rapl_io` |
| `usr/bin/linux-hw-monitor-rdpru` | `src/sensors/AmdRdpruProbe.{cpp,h}`; target of the same name |
| `usr/bin/linux-hw-monitor-diagnostic-gpu` | `src/tools/DiagnosticGpuWorkload.cpp`, `src/app/DiagnosticLoadGpuProtocol.h`; target of the same name |
| `usr/libexec/linux-hw-monitor/lhm-rapl-helper` | `src/tools/RaplHelper*`, `lhm_rapl_io` sources and headers listed in CMakeLists.txt; target `lhm-rapl-helper` |
| `usr/libexec/linux-hw-monitor/lhm-rapl-setup` | `src/tools/RaplSetup*`; target `lhm-rapl-setup` |
| `usr/libexec/linux-hw-monitor/lhm-ata-smart` | `src/tools/AtaSmartHelper.cpp`, `AtaSmartPages.h`, `src/sensors/AtaSmartProtocol.{cpp,h}`; target `lhm-ata-smart` |
| `usr/libexec/linux-hw-monitor/renoir/lhm-fch-read` | `packaging/rsmu/read-fch.cpp`; target `lhm-fch-read` |
| `usr/lib/lhm/amdgpu-renoir-stock/sign-file` | exact Ubuntu43 kernel `scripts/sign-file.c` and `scripts/ssl-common.h`; independently compiled with GCC15 and pinned OpenSSL development/runtime inputs |

The application recipe uses Release/Ninja, `-DLHM_REDACT_SOURCE_PATHS=ON`,
`-O3 -DNDEBUG`; ordinary compiler and Qt versions are host prerequisites recorded
by build logs, not a complete reproducible toolchain lock. Internal LHM static
libraries do not mean Qt is statically linked. The configured Adwaita backport
path is empty for this candidate; no custom Qt/Adwaita plugin is shipped.

## Kernel modules and sign-file

| Component | Copies / source / terms |
|---|---|
| IT8665 | two `.ko`, kernels 43 and 44; `packaging/it8665/{lhm_it8665_wmi.c,Makefile}`; explicit `GPL-2.0-only` |
| Pinnacle SVI2 | two `.ko`, kernels 43 and 44; `docs/diagnostics/pinnacle-ridge/svi2/{lhm_pinnacle_svi2_probe.c,Makefile}`; source SPDX `GPL-2.0`, normalized `GPL-2.0-only` |
| Pinnacle UMC | two `.ko`, kernels 43 and 44; `packaging/umc/{lhm_umc_word_probe.c,snapshot.h,Makefile}`, `LHM_UMC_PINNACLE_RESEARCH=1`; source SPDX `GPL-2.0`, normalized `GPL-2.0-only` |
| ryzen_smu 0.1.5 | two `.ko`, kernels 43 and 44; `third_party/ryzen_smu`, upstream `e12da12c14e24e1eb4a5aef8fc05339fd2744eca`, Leonardo Gates, 2020; SPDX `GPL-2.0`, normalized `GPL-2.0-only`; full upstream GPLv2 retained |
| AMDGPU/Renoir STAPM | one `.ko`, **kernel 43 only**; full Ubuntu linux-source 7.0.0-43.43, ordered stock cumulative patch then STAPM patch, both under `docs/diagnostics/renoir-q0/`; mixed GPL/MIT with individual alternatives and copyright notices retained |

The obsolete SPDX identifier `GPL-2.0` means version 2 only, not "or later"
([SPDX definition](https://spdx.org/licenses/GPL-2.0.html)). The source kernel's
own `LICENSES/preferred/GPL-2.0` expressly confirms the same distinction. This
applies to ryzen_smu and the existing probes irrespective of the eventual
license selected for the separate application.

The ryzen_smu tree already includes
`packaging/diagnostics/ryzen-smu-pinnacle-pm-trace.patch`; retain that explanatory
patch, but do not apply it a second time. No claim is made that later probes
are upstream ryzen_smu code or that a top-level application license relicenses
these files.

AMDGPU `MODULE_LICENSE("GPL and additional rights")` is a loader string, not a
complete license expression. The full AMD source subtree includes MIT text,
`GPL-2.0 OR MIT`, `GPL-2.0-only` and `GPL-2.0+` tags, and files with full legacy
notices. These statements apply per file. A scan of every AMD file does not
prove every such file was linked into this `.ko`; the complete source tree
preserves their actual terms without flattening them to one new license.

AMDGPU is built against pinned Ubuntu43 generic/common headers, exact `.config`
and `Module.symvers`, relative Kbuild `srctree` and `include/trace`, GCC15 and
`strip --strip-debug`. The stock Ubuntu modules package supplies vendor checksum
and build-ID metadata only; its complete stock module is not copied into the
payload. Prior compile-only success on 44 is not qualification or shipment.

The installed Renoir UMC DKMS source is
`usr/src/lhm-renoir-umc-1/{dkms.conf,Makefile,lhm_umc_word_probe.c,snapshot.h}`.
Its `MAKE[0]` uses `LHM_UMC_RENOIR=1`; resulting name is `lhm_umc_renoir_probe`.
This is distinct from prebuilt Pinnacle UMC and is not an additional shipped
ELF. Preserve its GPLv2 source and the matching DKMS build/install recipe.

`sign-file.c` explicitly permits LGPL **2.1 or any later version**; it has no
SPDX line in this exact source. `ssl-common.h` says `LGPL-2.1+`, the same scope.
Copyright Red Hat 2014–2016, Intel 2015, Hewlett Packard Enterprise Development
2016 and authors are preserved in [sign-file/](sign-file/). The correct normalized
identifier is `LGPL-2.1-or-later`, not GPLv2. Its `libcrypto.so.3` is dynamically
linked; OpenSSL itself is not included in the `.deb`. Full LGPL2.1 and GPL2 texts
are retained; the actual source and build commands accompany any source release.

## Qt modules, tools and embedded translations

The actual 6.10.2 public headers for **Core, Gui, Widgets, DBus, Concurrent, Svg**
carry:

`LicenseRef-Qt-Commercial OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only`.

This is an alternative expression, not a simultaneous obligation to use all
four licenses and not proof of a commercial agreement. QtCore/Gui/Widgets/DBus/
Svg SONAMEs are `DT_NEEDED` by the application; Concurrent is a CMake dependency
whose template/header use need not create a `DT_NEEDED` entry. The RAPL helper
needs QtCore. QtWaylandClient is a runtime package dependency and its actual
6.10.2 public header has the same expression. QtTest has this expression on its
public library header. It belongs to the external internal-test environment
and is absent from the public build and package payload.
Qt Charts, QML, Quick, Network, OpenGLWidgets, WaylandCompositor and other modules
installed on the build machine are not thereby LHM's directly linked modules.
Qt may itself load further system plugins/dependencies at runtime.

Qt shared libraries, Qt plugins, `moc`, `rcc`, `lrelease` and `lupdate` are not
bundled. The tools are GPL-3.0-only WITH Qt-GPL-exception-1.0 (commercial
alternative available). Exception 1 permits larger works containing tool output
under chosen terms if its stated independence/output conditions hold. Exception
2 concerns combining the tool application with plugins and has a source-notice
condition; it is not a general exception for every Qt asset. Preserve the
[full exception](licenses/Qt-GPL-exception-1.0.txt) and
[Qt package notices](system-notices/qt6-base-dev.copyright).

**Qt translations really are shipped inside the main ELF.**
`qt_add_lrelease(MERGE_QT_TRANSLATIONS QT_TRANSLATION_CATALOGS qtbase)` merges
host `qtbase_en.qm`, `qtbase_de.qm`, `qtbase_ru.qm` into `lhm_en.qm`, `lhm_de.qm`,
`lhm_ru.qm`, then `qt_add_resources` embeds these under `/i18n`. They are not
standalone Qt shared libraries and cannot be excluded from the inventory merely
because there is no Qt `.so` in the package.

The official exact-version source archive is pinned at SHA-256
`b3b3813bc9d76b545716dc8b6e659fa71b6e2bc14569e9fab6dab8b30650a644` with the official
checksum saved alongside it. Original [German](qttranslations/translations/qtbase_de.ts)
and [Russian](qttranslations/translations/qtbase_ru.ts) sources, together with the
empty English TS specified by upstream CMake, reproduce **all three host QM
inputs byte for byte** with installed Qt6.10.2 `lrelease`; see
[reproduction.json](qttranslations/reproduction.json) and
[qt-translations-inputs.json](qt-translations-inputs.json).

The exact upstream [translations/CMakeLists.txt](qttranslations/translations/CMakeLists.txt)
lines 260–270 assigns `QT_LICENSE_ID "QT_COMMERCIAL_OR_BSD3"` to the Translations
SBOM and associates `qm_files` with their `ts_files`. The matching Qt6.10.2
[license mapping](qttranslations/QtPublicSbomLicenseHelpers.cmake) maps it to
`LicenseRef-Qt-Commercial OR BSD-3-Clause`. The current primary
[Qt QUIP18 translation policy](https://contribute.qt-project.org/quips/18/#qt-translations)
agrees. This exact build metadata is the basis for recording the embedded Qt
translation content as **BSD-3-Clause**, with copyright The Qt Company Ltd.
and contributors; the preserved distribution copyright file lists 2017–2021.
Full [upstream BSD3 text](qttranslations/LICENSES/BSD-3-Clause.txt) is retained.

There is conflicting coarse metadata: installed `qt6-translations-l10n`
`copyright` labels all upstream files GPL3-with-exception, and upstream
`licenseRule.json` has a generic module fallback allowing LGPL/GPL. Both are
preserved, rather than silently changed. The file-specific QM/TS SBOM assignment
is stronger evidence than those broad defaults. Do not transfer the tools'
GPL exception to data as an invented permission.

Consequently the merged translation content does **not**, on this evidence,
require LHM's own independent code to be GPL: MIT remains viable on this point
if the BSD3 notice, conditions and disclaimer accompany binary distribution.
GPL3 for LHM's own code is also possible on this point. Neither choice relabels
the translations or grants rights to NVIDIA/PM data. Using the LGPL3 alternative
for the dynamic Qt libraries requires the applicable notices, license texts and
user modification/replacement rights; do not claim LGPL compliance solely from
`DT_NEEDED` or from the absence of a bundled `.so`. See
[Qt obligations](https://www.qt.io/development/open-source-lgpl-obligations).

## Other system libraries and compiled header material

| Component | Relationship and verified terms |
|---|---|
| libsensors 3.6.2 | application `DT_NEEDED libsensors.so.5`; not bundled; **library** is LGPL-2.1-or-later. Do not confuse with lm-sensors programs GPL2+ |
| OpenSSL 3.5.5 | sign-file dynamic `libcrypto.so.3`; not bundled; Apache-2.0. Exact headers/runtime packages are external build inputs |
| Khronos EGL headers | `EGL/egl.h`, `eglext.h`, `eglplatform.h`, Apache-2.0; used to compile diagnostic-gpu |
| Khronos GLES2 headers | `GLES2/gl2.h`, MIT; `gl2platform.h`, Apache-2.0; transitive `KHR/khrplatform.h` has its complete MIT-style Materials grant |
| EGL/GLES runtime | diagnostic-gpu `dlopen("libEGL.so.1")` and `libGLESv2.so.2`; external system implementation, not bundled. Host libglvnd package has per-file MIT/Apache/BSD notices; a runtime provider can differ |
| glibc / libm / loader | ordinary system ELF dependencies; not bundled; glibc library LGPL-2.1-or-later with file-specific terms; keep system-library distinction separate from application code |
| libstdc++ / libgcc | external runtime dependencies; GPL-3.0-or-later WITH GCC-exception-3.1 for covered runtime files, as detailed by installed notices; header/template/compiler output is not automatically bare GPL |
| NVIDIA proprietary libraries | system `dlopen` dependencies, absent from payload; separate NVIDIA/LACT audit governs ABI notices and GPL compatibility analysis |

Exact build header hashes/notices are in [khronos/headers.json](khronos/headers.json).
[khrplatform.h](khronos/khrplatform.h) preserves the full copyright and grant.
An API header's declarations may leave compiled material; a system-library
entry does not mean that copied header text can be stripped of its notices.
The included Apache2/MIT and package notices preserve applicable attribution
without claiming that every external library or every file in its source is
shipped by LHM.

## Source release delivery

The runtime module-source tar contains five ryzen_smu files and two sign-file
files. Probe source and Renoir DKMS source are also shipped. **That is not a
complete AMDGPU corresponding-source delivery**: the full kernel source,
patches, configuration and compilation/install recipes must be available in the
actual accompanying source artifact. A URL, digest and fetch script alone do
not establish delivery. GPLv2 §3 includes the preferred source and scripts
controlling compilation and installation
([full GPLv2](licenses/GPL-2.0-only.txt)).

[RELEASE-MATERIALS.md](../RELEASE-MATERIALS.md) identifies the complete kernel
tar, eight locked build inputs, exact headers/config/symvers and official Qt
translation source requirements. The versioned lock records pinned input
versions and digests. [prepare-source-release.py](prepare-source-release.py)
assembles a separate deterministic source archive from the **final** source
snapshot, binary and provenance; it checks all declared hashes before copying.
It includes full kernel source and all per-file notices, not only the AMDGPU
subtree extracted during compilation. Both kernel header packages for each
kernel preserve Kbuild scripts, generated interface headers and configs.

The release workflow runs the script after the final build and retains the
resulting source archive digest and inventory with the matching external binary
artifacts. Historical verification logs and inventories are maintained outside
this public tree. Complete third-party archives retain their original contents,
including any upstream tests and all per-file notices. Source delivery with
equivalent access alongside the matching binary remains required; links alone
do not establish it. Full LGPL source requirements for sign-file and applicable
notices remain independent of the chosen application license.

## Image and other resource inventory

[resources.json](resources.json) lists every image path/hash, embedding and
installation status, and derivation. The inventory contains **42 physical image
files**: **33 original artworks** (31 existing icons plus the application icon
and splash) and nine derived PNGs. **37 files are embedded**. Five source files
are unembedded: the original application icon and splash, `more_vertical.svg`,
`ui_auto_layout.svg` and `ui_settings.svg`. The eight derived application icons
are also installed in the desktop hicolor icon hierarchy.

The author confirmed **CC BY 4.0**, with attribution to **Garant DevLab**, for
the original 31 icons and separately for the application icon and splash.
The grant covers the exact originals and derivatives in the inventories;
it is separate from the MIT code license. See the
[resource notice](../RESOURCES-NOTICE.md).

For the original 31 icons, the author confirmed ChatGPT generation, with possible
later editor processing. The application icon and splash are existing artwork
provided by the author. Generation dates, sessions and rights to input references
are not documented. Historical visual-review montages apply to the original
31 icons and are maintained outside the public tree; those observations do not
prove uniqueness or eliminate third-party rights. Per-file derivation records
identify the generated variants without extending the prior visual review.

The current [OpenAI Europe Terms, Content](https://openai.com/policies/eu-terms-of-use/#content),
updated 16 January 2026 and checked 27 November 2026, assign OpenAI's rights,
if any, in Output to the user to the extent permitted by applicable law. The
terms separately require rights to Input and explain that Output can be
nonunique. This is not a guarantee of copyright protection, exclusivity or
absence of third-party rights; the generation-time terms and account/service
are not independently known here.

Other embedded resources are the two PM-format JSON documents and seven LHM
translation catalogs (with the Qt contributions detailed above). Installed
hardware profile JSON/Markdown and runtime documentation are additional source
artifacts; PM-field origins and permissions stay subject to the PM audit.
No fonts, audio or video exist in `src/resources`.

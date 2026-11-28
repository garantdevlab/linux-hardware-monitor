# Source-first universal amd64 package

This recipe builds a **local candidate** from this source tree. It does not
install packages, load modules, alter system services or publish a release.
The application version remains the version in CMakeLists.txt; compare candidates
by SHA-256, never by the version string alone.

Build host: amd64 Linux, Python 3.11.8+, CMake/Ninja, Qt 6 Core/Gui/Widgets/DBus/Svg/
Concurrent and LinguistTools, libsensors development headers, GCC/G++ 15,
GNU make/binutils, patch, dpkg-dev, zstd, pkg-config, and an OpenSSL runtime.
No kernel development packages need to be installed: the locked Ubuntu header
packages are extracted into the work directory. OpenSSL headers and the matching
link-time libcrypto are also extracted, not installed. Other host build tools
are ordinary environment prerequisites; their actual versions are recorded in
the build log, not claimed to be part of the external binary-input lock.

```bash
work=$(mktemp -d /tmp/lhm-universal.XXXXXX)
cache="$HOME/.cache/lhm-package-inputs"
python3 -B packaging/universal/build.py --work "$work" --cache "$cache" --phase fetch
python3 -B packaging/universal/build.py --work "$work" --cache "$cache" --jobs 8
```

Version 0.2.0-1 builds from the public application and packaging sources.
Internal regression suites, QtTest, fixtures, generators, reference outputs and
acceptance reports are maintained outside this tree and are not build inputs.

`fetch` is the only network phase. It downloads the exact versions and verifies
SHA-256 before use. Subsequent phases are offline. For isolated work, use
`--phase app`, `--phase modules`, `--phase small-modules`, `--phase amdgpu` or `--phase sign-file`. Module/sign-file failures
are recorded in component-results.json; independent module components continue.
The default full run rebuilds the application/modules and assembles in the same invocation. Component-only phases never emit a .deb. Extracted headers/source are recreated from verified inputs; mutable extraction markers are not trusted. A work-directory lock prevents concurrent builds from changing those inputs. Use a fresh work directory for the final candidate. Output: output/*.deb,
*.sha256, payload-check.json; commands and compiler output: logs/*.log.

## Fixed kernel scope

| Kernel | Shipped prebuilt modules |
|---|---|
| Ubuntu 7.0.0-43.43 / 7.0.0-43-generic | IT8665 WMI, Pinnacle SVI2, Pinnacle UMC, ryzen_smu, AMDGPU/Renoir STAPM |
| Ubuntu 7.0.0-44.44 / 7.0.0-44-generic | IT8665 WMI, Pinnacle SVI2, Pinnacle UMC, ryzen_smu |

The AMDGPU overlay is built and shipped **only for 43**. A previous successful
compile against 44 did not qualify it for 44. Runtime board/BIOS/CPU gates remain
in place. Renoir UMC is supplied as its existing DKMS source, not a new prebuilt
module; a DKMS compilation alone is not a hardware-support claim.

AMDGPU uses the exact Ubuntu 43 source with stock cumulative patch, followed by
STAPM patch (both --fuzz=0). No historical q0 patches are reapplied on top. The
stock Ubuntu modules package supplies only the vendor checksum/build-ID input;
its vendor binary is not shipped. sign-file is compiled from the same kernel
source against the pinned OpenSSL dev/runtime inputs. Its libcrypto dependency
is discovered by dpkg-shlibdeps together with all shipped userspace ELF files.

Included ryzen_smu source is already patched; its upstream commit and patch are
listed in inputs.lock.json. No old LHM .deb, private build/ directory, Git object,
local RUN report, or test fixture is a build input. Source files required by DKMS
and module diagnostics remain legitimate runtime payload. Internal regression executables and
all replay fixture datasets are excluded by payload-policy.json
and verify_package.py (including recursive checks of module-source archives).
The user-facing CPU autotest and standard diagnostic helpers remain shipped.
Complete pinned third-party source archives retain their upstream contents,
including any upstream tests; they are separate accompanying-source inputs.

The recipe preserves the user's archive-opening feature. The user supplies an
authorized archive; the application needs no bundled historical or synthetic
archive. See REPLAY.md. Licensing/publication and hardware acceptance are separate
steps; a successfully built candidate is not a qualified public release.

Kbuild runs from each external module directory with a relative srctree/include path. This keeps private work paths out of UBSAN diagnostic strings without disabling UBSAN or changing the kernel configuration.

# Binary and accompanying source materials

This guide describes material preparation for the Linux Hardware Monitor
0.1.0-97 local candidate. LHM's own code is licensed under MIT (root LICENSE);
the 42 inventoried image files use [CC BY 4.0](RESOURCES-NOTICE.md). This guide does not
approve publication, issue NVIDIA additional permission, or issue a written source offer.
See [NOTICES.md](NOTICES.md) and [COMPONENTS.json](COMPONENTS.json) for the
confirmed component terms and unresolved decisions. Existing module licenses
retain their own scope; the LHM code and resource grants do not relicense them.

A release must identify the binary by SHA-256, preserve its per-file inventory,
and provide the matching accompanying source artifact with equivalent access
from the same release location. A source URL, download hash or fetch script on
its own is not a statement that complete source has been delivered. No public
release location has been established by this guide.

The separate accompanying source archive must contain:

1. The exact preferred-form LHM source snapshot, resources and translations,
   with CMakeLists.txt, module/DKMS source and scripts controlling compilation,
   packaging, installation and removal; its per-file hashes must match the
   binary's build provenance. LHM's internal tests, QtTest dependencies, fixtures,
   generators, reference outputs and acceptance reports are maintained outside
   the public source snapshot and are not inputs to the runtime build. The user
   CPU autotest, diagnostic helpers and external archive replay are retained.
2. The **complete** pinned Ubuntu kernel source for `linux-source-7.0.0`
   `7.0.0-43.43`, not only the AMDGPU source subset. The source package SHA-256 is
   `208b9997b555c9494535edd0dee6f0ee67a7ccddc180fb40c30218f06bd2dc59`;
   its complete inner tar SHA-256 is
   `e2d3ecb74dabd037458e173f53a9b2eaced0039f65594c7ed38e60d3e6bab7ab`.
   Preserve original per-file copyrights and licenses throughout it, together
   with the complete upstream archive contents, including upstream tests.
3. The exact ordered AMDGPU stock cumulative patch and then STAPM patch from
   `docs/diagnostics/renoir-q0/`. These target only qualified Ubuntu43.
   Successful compilation for44 does not add a shipped/qualified overlay.
4. Both generic/common header packages for Ubuntu43 and Ubuntu44, including
   Kbuild scripts, generated interface headers, exact `.config` and
   `Module.symvers`. Preserve the flags and build commands used for each module.
5. The already-patched `third_party/ryzen_smu` source, full upstream GPLv2 and
   explanatory patch identifying changes; do not apply that patch twice.
   Include IT8665, Pinnacle SVI2, Pinnacle UMC and Renoir UMC DKMS preferred
   sources and their different build flags/configuration.
6. The exact `scripts/sign-file.c` and `ssl-common.h`, LGPL2.1-or-later notices,
   complete LGPL2.1 text and the host compilation command. Pinned OpenSSL3.5.5
   development/runtime inputs provide headers and external dynamic libcrypto;
   its shared library is not bundled into the runtime package.
7. All eight hash-locked external inputs used by the packaging recipe. The
   stock Ubuntu modules package is an identity/checksum/build-ID input; its
   stock AMDGPU binary is not itself a shipped overlay. The recipe's lock file
   records each filename, version, source URL and SHA-256.
8. The exact Qt6.10.2 translation TS sources, original license/build metadata,
   and full BSD3 text. The official source archive SHA-256 is
   `b3b3813bc9d76b545716dc8b6e659fa71b6e2bc14569e9fab6dab8b30650a644`.
   Include the empty English TS generation recipe, and retain the seven actual
   input QM digests and byte-reproduction evidence.
9. LHM's root LICENSE, RESOURCES-NOTICE.md and its exact 42-file image inventory
   (33 original artworks and nine derivatives),
   full applicable third-party license texts, original notices, final build provenance,
   component/asset registry, tool and host dependency versions, compilation
   logs/commands and a complete source-archive inventory with digests. Preserve
   confirmed third-party terms; unconfirmed origins must remain explicit.

The source preparation script `docs/legal/components/prepare-source-release.py`
in the source distribution checks the binary digest, every declared source
hash, eight external inputs and full kernel tar, then assembles a deterministic
archive and digest. It requires the final source snapshot, matching binary and
provenance; an older version's artifact is not a substitute. The full kernel
source may remain inside the included verified source `.deb`; the script can
also retain the explicit complete inner tar.

Build with the source distribution's `packaging/universal/build.py` and
`inputs.lock.json`, following its README host prerequisites. With all eight
inputs already present, later build phases can run offline without the fetch
phase. Qt6.10.2 tools/libraries, translation inputs, libsensors development files
and ordinary compiler/build utilities remain documented host prerequisites;
this recipe is not a fully pinned reproducible operating-system image.

The runtime package's small `module-sources.tar.gz`, probe files and DKMS source
are useful material, but they do not themselves provide the complete AMDGPU
corresponding source. Actual source delivery and required notices must be
verified for the final binary before a distribution-compliance claim is made.
The source-release archive does not itself resolve third-party rights, PM provenance,
HWiNFO-related rights, or NVIDIA System Libraries analysis by itself.

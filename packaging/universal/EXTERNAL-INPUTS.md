# External build inputs

All files are obtained from the official Ubuntu archive, verified by SHA-256 and extracted without installation. The exact data are also in external-inputs.json.

| Component | Version | File / official source | SHA-256 |
|---|---|---|---|
| linux-source-7.0.0 (all) | 7.0.0-43.43 | [linux-source-7.0.0_7.0.0-43.43_all.deb](https://archive.ubuntu.com/ubuntu/pool/main/l/linux/linux-source-7.0.0_7.0.0-43.43_all.deb) | `208b9997b555c9494535edd0dee6f0ee67a7ccddc180fb40c30218f06bd2dc59` |
| linux-headers-7.0.0-43 (all) | 7.0.0-43.43 | [linux-headers-7.0.0-43_7.0.0-43.43_all.deb](https://archive.ubuntu.com/ubuntu/pool/main/l/linux/linux-headers-7.0.0-43_7.0.0-43.43_all.deb) | `d4331dc6efa52279f568f61b2aff7b3bc667e3065e1710e0fbcaf134092babe7` |
| linux-headers-7.0.0-43-generic (amd64) | 7.0.0-43.43 | [linux-headers-7.0.0-43-generic_7.0.0-43.43_amd64.deb](https://archive.ubuntu.com/ubuntu/pool/main/l/linux/linux-headers-7.0.0-43-generic_7.0.0-43.43_amd64.deb) | `fa80755cb1db418ec540f86f31c3dd9d9ef27ad6145ef89241573d90cd722e47` |
| linux-headers-7.0.0-44 (all) | 7.0.0-44.44 | [linux-headers-7.0.0-44_7.0.0-44.44_all.deb](https://archive.ubuntu.com/ubuntu/pool/main/l/linux/linux-headers-7.0.0-44_7.0.0-44.44_all.deb) | `d5acaf7d2ef996f1b35e762085207eac266ca4fca82f76dd876082353f06f6b2` |
| linux-headers-7.0.0-44-generic (amd64) | 7.0.0-44.44 | [linux-headers-7.0.0-44-generic_7.0.0-44.44_amd64.deb](https://archive.ubuntu.com/ubuntu/pool/main/l/linux/linux-headers-7.0.0-44-generic_7.0.0-44.44_amd64.deb) | `bff6f14763c5e80d426fe226c3a7aafc94a0e3ef753c5f6a5ab6e37d6a5dc07b` |
| libssl-dev (amd64) | 3.5.5-1ubuntu3.7 | [libssl-dev_3.5.5-1ubuntu3.7_amd64.deb](https://archive.ubuntu.com/ubuntu/pool/main/o/openssl/libssl-dev_3.5.5-1ubuntu3.7_amd64.deb) | `d1cf6cafb141490b7020e392964b1f901835d60cb88c3a68ef0f95ef5e930de4` |
| libssl3t64 (amd64) | 3.5.5-1ubuntu3.7 | [libssl3t64_3.5.5-1ubuntu3.7_amd64.deb](https://archive.ubuntu.com/ubuntu/pool/main/o/openssl/libssl3t64_3.5.5-1ubuntu3.7_amd64.deb) | `3ff73e121f6cd4f19e80ab4329dfd914108b3936c9db3708200203a9b245b34d` |
| linux-modules-7.0.0-43-generic (amd64) | 7.0.0-43.43 | [linux-modules-7.0.0-43-generic_7.0.0-43.43_amd64.deb](https://archive.ubuntu.com/ubuntu/pool/main/l/linux/linux-modules-7.0.0-43-generic_7.0.0-43.43_amd64.deb) | `e10dbe69cf2d9638f83541e429794524e397671cb00e4bf9c7f25aea9c2a0ad8` |

Kernel source tar SHA-256: `e2d3ecb74dabd037458e173f53a9b2eaced0039f65594c7ed38e60d3e6bab7ab`. The four common/generic header packages provide their matching configuration and Module.symvers. No kernel headers or sign-file executable are borrowed from the installed host; the recipe compiles the shipped sign-file from kernel source with the pinned OpenSSL development/runtime inputs. The vendor modules package is used only for the expected stock AMDGPU checksum and build-ID note, never as the overlay payload.

Included ryzen_smu0.1.5 source is based on commit `e12da12c14e24e1eb4a5aef8fc05339fd2744eca` of leogx9r/ryzen_smu, with the included Pinnacle PM trace patch already applied. Keep its original notices and COPYING.upstream; do not reapply the patch. Local IT8665, SVI2 and UMC source paths and module licenses are retained in the repository/source bundle. Linux AMDGPU uses the stock cumulative patch followed by STAPM; all base-file notices remain applicable.

This manifest pins build inputs, not the application's license. Selection of the own-code license, complete third-party notices and NVIDIA analysis remain separate publication work. The build candidate is not a permission to redistribute unidentified third-party material.

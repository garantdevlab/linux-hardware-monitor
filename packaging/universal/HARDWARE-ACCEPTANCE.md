# Hardware acceptance of a newly built candidate

## Tested configurations

Hardware acceptance of 0.2.0-1 was confirmed on all three systems on 28 November 2026. The accepted package SHA-256 is `f23651bf08f4cecba57474851c49588d016d35a9326970cb233e56c68191b313`. The table retains the kernel and driver details from the earlier recorded checks. The confirmation for 0.2.0-1 did not specify a kernel or driver breakdown.

| Processor | Board or laptop | BIOS | Graphics | RAM | Storage | Distribution | Previously tested kernels | GPU drivers | Earlier LHM checks |
|---|---|---|---|---|---|---|---|---|---|
| AMD Ryzen 9 5950X | Gigabyte B550 AORUS PRO V2 | F18 | Palit GeForce RTX 4080 16 GB | 64 GB DDR4 at 3600 MT/s | Samsung 990 PRO 2 TB and 850 EVO 250 GB; GOODRAM PX600 1 TB (SSDPR-PX600-1K0-80) and CL100 960 GB (SSDPR-CL100-960-G3); Kingston SA400S37120G and SUV400S37120G, 120 GB each | Ubuntu 26.04.1 LTS | 7.0.0-43-generic | NVIDIA 595.99.02 | 0.1.0-89 hardware acceptance; targeted NVIDIA check on 0.1.0-100 |
| AMD Ryzen 7 4800H | ASUS ROG Strix G713IC | G713IC.329 | AMD Radeon Renoir iGPU + NVIDIA GeForce RTX 3050 Laptop GPU 4 GB | DDR4 at 3200 MT/s; Linux reported 14.54 GiB usable, installed capacity unconfirmed | Intel SSDPEKNU512GZ 512 GB; Samsung 980 PRO 500 GB | Ubuntu 26.04.1 LTS | 7.0.0-43-generic, 7.0.0-44-generic | AMDGPU from the tested kernels, including the tested STAPM overlay on 43; NVIDIA 595.99.02 | 0.1.0-89 |
| AMD Ryzen 7 2700X | ASUS ROG Strix B350-F Gaming | 6203 | Palit GeForce GTX 1080 Ti GameRock 11 GB | 32 GB Kingston Fury DDR4 at 2933 MT/s | GOODRAM PX500 512 GB (SSDPR-PX500-512-80-G2) | Ubuntu 26.04.1 LTS | 7.0.0-43-generic, 7.0.0-44-generic | NVIDIA 580.178.04 | 0.1.0-89 |

## Procedure for a new candidate

Record the package and installed ELF SHA-256, package version, kernel build, desktop/session,
scale, language/theme, active source statuses and optional helper versions. Keep
raw diagnostic archives private until they have been reviewed for identifiers.
A compile or synthetic replay result does not establish hardware accuracy.

On each target: check ordinary launch, table updates/units/statuses, settings,
monitoring and return, restart/profile retention, diagnostics export, and sleep/
resume. Record when fresh samples arrive, missing phases, load verification,
outliers and errors. Exercise protected operations through their actual Polkit
flow, including cancellation where applicable. Do not treat unavailable as zero.

| Platform | Specific checks for the new candidate |
|---|---|
| Vermeer | RAPL package/cores, SMU PM identity and freshness, effective clocks/C0 under controlled load, SoC rail voltage against an independent source, derived EDC label/formula, DRAM read/write and separate CCD response; memory/board/NVIDIA channels and saved verifications |
| Renoir | Native display/layout, gpu_metrics identity and freshness; exact 43 AMDGPU/STAPM activation/build ID, valid TDC/STAPM snapshots, GPU ownership/load, suspend/resume, signing and rollback; independent UMC DKMS and BCLK; full PM transport must keep NO_SAFE_ROUTE without a safe route |
| Pinnacle Ridge | Both shipped kernel variants where previously qualified, IT8665 WMI publication, SVI2 and PM/RAPL freshness after sleep, all 32 thread-frequency rows, UMC snapshot/DDR4, NVIDIA/network/SMART; service stop/ownership behavior |

Save one ordinary diagnostic report and one applicable load/sleep diagnostic
archive per platform, including actual helper/service state and reasons for
skipped operations. Compare with external instruments or independent supported
sources for claims of units/semantics. For firmware temperature slots, preserve
slot identity and do not assign physical cores without separately established
topology.

For AMDGPU verify the exact running kernel, loaded module build identity and
snapshot endpoints after reboot. Confirm return to the original vendor module
and initramfs after rollback. The 44 prebuilt Pinnacle/board modules do not imply
an AMDGPU overlay for 44. The source bundle includes no such overlay binary.

Run results belong in a separate dated acceptance report with candidate hashes.

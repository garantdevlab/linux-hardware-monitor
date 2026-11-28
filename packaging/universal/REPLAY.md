# Opening user-supplied replay archives

Archive opening is a supported standalone application mode. No bundled test
archive is required. Obtain an archive you are authorized to use and keep its
manifest together with the referenced frame files.

```bash
linux-hw-monitor --replay-renoir-pm /path/to/archive
linux-hw-monitor --replay-renoir-pm /path/to/archive --replay-report /path/to/output.json
```

The first command opens the archive window; after delivery of all frames its
save action is enabled. The second writes the replay report. The session uses
separate replay source/model identities and does not overwrite live telemetry
settings or history. Sequence and timestamps describe replay delivery.

The loader accepts its legacy qualified Renoir manifest and explicit synthetic
manifests. It checks format, bounded size, order, ordinary files and SHA-256;
synthetic inputs also have an aggregate payload digest. A synthetic origin is
preserved in JSON and does not claim ASUS hardware or a real BIOS. Mixed
synthetic/legacy provenance is rejected. The historical ABI name
`hwinfo_snapshot` is a format selector, not evidence of how a supplied file was
obtained.

Reports contain SensorId, units, values, availability/status and input hashes.
This mode is offline; it does not provide a safe live transport for full Renoir
PM Table. Existing q0 archive replay is also retained in the executable. Internal regression
fixtures, reference outputs and generators are maintained outside the public
source tree and are not installed by this package. The user-facing CPU autotest
and diagnostic recording remain available in Settings → Diagnostics.

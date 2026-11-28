# PM reference sources and retained notices

## Renoir 0x00370005

The rewritten Renoir archive map uses the word indices and field semantics in
[mann1x/ryzen_monitor_ng `bcdd3e35e0f911c216dd23c655717a9d8ac89905`](https://github.com/mann1x/ryzen_monitor_ng/blob/bcdd3e35e0f911c216dd23c655717a9d8ac89905/src/pm_tables.c#L1817).
LHM calculates byte offsets as four times the documented word index. It uses
its own catalog and existing replay reader. The rewrite uses published ABI
facts and retains LHM's archive admission and value checks.

The reference file contains GPLv3-or-later notices from ManniX and Florian
Huehn. The project repository displays AGPLv3. The upstream code and comments
are referenced by URL. MIT covers LHM-owned contributions.

LHM's first Renoir decoder was recorded on 18 November 2026. It used field
offsets from a historical static audit. The catalog migration later that day
moved byte-layout knowledge into JSON while retaining LHM's typed reader and
percentage calculations. The replay projection, recorded on 21–22 November,
maps the decoded fields to LHM SensorIds, units and labels. The regenerated
catalog substantiates all 27 offsets from the pinned public file. The current
C++ reader and projection implement LHM's catalog, value checks and replay
contract. The upstream pointer assignments, comments and rendering code are
references.

The legacy selector `hwinfo_snapshot` and the 2,212-byte minimum are retained
for archive compatibility. The minimum originated in the historical format
audit. It is an input admission threshold, and the precise firmware table
size remains unknown. Linux gpu_metrics and q0 are distinct live interfaces.
The release provides no historical captures or binary analysis.

## Vermeer 0x00380805

The Vermeer map uses 26 fields from the published
[0x380805 word layout](https://github.com/hattedsquirrel/ryzen_monitor/blob/7529c7cfc2688d9781912c84adfc0343d83dc78c/src/pm_tables.c#L256).
LHM derives each byte offset as four times the word index. The pinned layout
and 92 owned Linux frames from a Ryzen 9 5950X support the 2,288-byte size.
Field IDs, value checks, conversion factors and live admission belong to
the LHM catalog. The [field ledger](pm/FIELD-LEDGER.md) records the exact
source positions and the limitations for individual fields.

In the Linux series, FCLK was near 1,800 MHz. The active-core count agreed
with the sum of the 16 C0 percentages divided by 100 to within 0.002 cores.
SoC voltage at word 45 was 1.11876–1.12071 V. It agreed within 0.006% with SoC
rail power divided by current in the same frame. This is an internal
consistency check. Physical voltage calibration and the exact rail
measurement path remain unverified.

The public map names word 30 `PPT_FREQUENCY`. It matched the separate
`CCLK_LIMIT` word 147 in these frames. The label reflects its association
with PPT. Word 48 is FCLK, with effective FCLK separately mapped at word 49.
The decoder keeps the EDC estimate defined by the
[published relationship](https://github.com/hattedsquirrel/ryzen_monitor/blob/7529c7cfc2688d9781912c84adfc0343d83dc78c/src/ryzen_monitor.c#L184-L185).
It takes the greater of TDC and the EDC factor scaled by mean C0 residency
when all 16 C0 slots are valid. Both branches occur in the Linux series.
LHM's 8 November 2026 research record credits the published relationship,
and its 9 November decoder already implements it. The HWiNFO comparison
was recorded on 12 November. LHM uses checked values, a fixed 16-slot mean
in double precision and an optional result. The upstream calculation
uses its own enabled-core handling. Physical peak current and the thermal
value's averaging window remain unverified.

The examined [pm_tables.c notice](pm/upstream/ryzen_monitor/pm_tables.c.notice.txt)
and [ryzen_monitor.c notice](pm/upstream/ryzen_monitor/ryzen_monitor.c.notice.txt)
state **GPLv3 or any later version**. The map identifies Florian Huehn
(2021–2022). The estimator's file identifies Florian Huehn (2020–2021) and
acknowledges work by Leonardo Gates.
The [root LICENSE](pm/upstream/ryzen_monitor/LICENSE) contains **AGPLv3**.
The [GPLv3 text](components/licenses/GPL-3.0-only.txt) is also supplied.
The rewrite uses layout facts and the mathematical relationship. The
upstream implementation and comments are references. MIT covers the
LHM-owned catalog and decoder expression. This record addresses the
rewritten map and decoder. Any separate historical material requires its
own provenance and permissions review.

## Other PM references

RyzenAdj, revision `5775fc3e6dbb25c7030ee2d100a1bdd6e8bf2d0a`, supplies public
getter/offset corroboration. Its [root LGPLv3 text](pm/upstream/RyzenAdj/LICENSE),
[API file notice](pm/upstream/RyzenAdj/api.c.notice.txt),
[header notice](pm/upstream/RyzenAdj/ryzenadj.h.notice.txt), and
[main file notice](pm/upstream/RyzenAdj/main.c.notice.txt) retain their distinct
scope; `main.c` has a GPL-2.0 marker. The source release preserves the exact
upstream revision, notice digests and source references.

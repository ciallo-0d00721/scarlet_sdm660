# Wayne GKI 6.12 physical DVFS

Two CPU policies and hardware frequency changes were verified on a physical
Xiaomi Mi 6X, using the official Android 16 GKI Image
`6.12.92-android16-6-gf4cf7d51e6be-ab16826813-4k`.
The existing PELT/schedutil scheduler is retained. No WALT replacement is needed
to obtain working frequency control.

## Physical result

The [sanitized raw record](evidence/physical-6.12.txt) and
[strict analysis](evidence/physical-analysis.json) contain:

| Cluster | CPU mask | Three requested points, MHz | Independent PMU result |
| --- | --- | --- | --- |
| little | 0–3 | 300 / 1401.6 / 1747.2 | All nine windows within 1% |
| big | 4–7 | 300 / 1747.2 / 2150.4 | All nine windows within 1% |

Both policies use `schedutil`. Under low duty work all four CPUs per cluster
were periodically awakened; each cluster's requested frequency stayed at
300 MHz across 20 observations. Under sustained work, PMU measured little
up to about 1843 MHz and big about 2208 MHz. Low duty observations are sysfs
requests, not independent idle hardware frequency measurements. The fixed
300 MHz PMU measurements independently establish that hardware can downclock.
All 24 PMU windows use cumulative cycle/enabled/running **deltas**, without
multiplexing. Eight pinned workers completed. Maximum recorded sensor
temperature was 53.2 C; governor and min/max settings were restored.

This is a short functional bring-up result. It does not establish sustained
stability, thermal mitigation at the passive trip, accurate voltage telemetry,
GPU acceleration, Android frame rate or physical touch acceptance.

## Drivers and changes

The sources under `driver/` derive from the preserved Qualcomm CPR v16 series
of 2026-12-19 and the SAW fixes of 2026-10-19. Original copyright/license
headers are retained. See [SOURCES.md](SOURCES.md).

Load order: existing board dependencies including SCM, SMEM, GCC, QFPROM,
RPM power/regulators, storage and reboot drivers, then `wayne-handoff`,
`wayne-guarded-saw`, `wayne-guarded-cpr-common`, `wayne-guarded-cprh`,
`wayne-guarded-osm`. `probe-test` is QEMU-only and is not packaged for the phone.

The shared guard requires eight online CPUs and cold OSM request/enable state,
prepares both SAWs and both CPRh/OSM domains, then commits both CPRh loops and
interfaces before enabling the OSM domains. It checks readable LUT, FSM,
corner and enable fields. Cold CPRh rejection precedes global register writes.
Errors latch; do not unload and retry a partly initialized controller.

A former local guard required a nonexistent physical hold provider and then
required readable secure sequencer RAM. Those were local inventions, not
requirements of the upstream API. Wayne returned zero through MMIO and SCM
even after SCM accepted an inert program-word write. This observation does
not prove erased firmware or a successful program write. The integration
therefore follows the upstream/vendor SCM **write status** contract; actual
functionality is separately established by physical PMU measurements.

The OSM cpufreq consumer adds standard frequency attributes, rejects indexes
outside the populated table, propagates OPP errors and reads back requests.
Readback of a request is never reported as actual frequency.

## Build

Use the exact mixed GKI output, cache, clang-r536225 and an arm64 GNU compiler:

```sh
export WAYNE_GKI_OUT=/absolute/path/to/out/rebuild
export WAYNE_GKI_CACHE=/absolute/path/to/cache
export WAYNE_CLANG=/absolute/path/to/clang-r536225/bin
bash tools/wayne-dvfs/build.sh
```

The script builds modules, verifies export CRC/allowlist closure, runs the
production guard test and API fixtures, builds the static acceptance program,
and rechecks the supplied physical record. Fixtures never establish DVFS.
`test/accept --live` requires the board to be initialized and mounted proc/sys.
It changes only policy governor/min/max, within the reported frequency table,
and restores original settings. A boot harness must provide a timeout,
evidence persistence and automatic bootloader return.

The standalone [DT](dt/wayne-dvfs.dts) uses the upstream mapping:
OSM little/big=0/1, CPRh big/little=0/1. It contains no `assigned-clocks` on
the CPRh/OSM nodes, so OF cannot change these clocks before the guard.
It retains the existing input/storage wiring and 70/110 C thermal trips.
Compile with `dtc -I dts -O dtb`; it is a board-specific bring-up DT.

## Android candidate and recovery

The Android desktop38 candidate keeps the exact original compressed GKI and
all five original ramdisk archives, appending one module archive. Its metadata
is in [desktop-packaging.json](evidence/desktop-packaging.json).
The candidate passed real-GKI QEMU module/Android init and storage checks.
Two physical timed temporary boots returned normally; fresh persistent
console data suffered bit corruption, so current desktop acceptance remains
unconfirmed. It has **not** been flashed. Phone boot/recovery hashes were
identical before and after the trials. No userdata format was performed.

The usable local Android image and restoration input are intentionally not
committed. Use the accompanying local handoff for exact hashes and paths.
Recovery for a temporary trial is rebooting to bootloader and booting the
preserved original recovery; no partition restoration is needed. Source
patch restoration was tested on an extra copy, leaving final outputs intact.

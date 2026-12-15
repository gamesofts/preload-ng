# Preload-NG 2.0

[![License: GPL v2](https://img.shields.io/badge/License-GPL%20v2-blue.svg)](https://www.gnu.org/licenses/gpl-2.0)
[![C](https://img.shields.io/badge/Language-C11-blue.svg)](https://en.wikipedia.org/wiki/C11_(C_standard_revision))
[![Linux](https://img.shields.io/badge/Platform-Linux-green.svg)](https://www.kernel.org/)

An **HDD-native, spare-RAM-aware adaptive readahead daemon** for Linux personal computers. Preload-NG 2.0 continuously learns from your real usage habits using an online multi-expert ensemble with closed-loop page-cache hit-rate feedback, turning spare RAM into a fast, zero-thrash accelerator for spinning hard drives.

---

## What's New in 2.0 (Complete Architecture Refactor)

1. **Online Multi-Expert Adaptive Ensemble (`prediction_algorithm = Adaptive`)**:
   - **Bounded Suffix-Tree VOMM (PPM-C with Exponential Aging)**: Learns multi-step workflows (`A -> B -> C -> D`) up to order 4 with bounded node count and exponential decay (old unused apps fade naturally, new habits rise rapidly).
   - **Sparse Co-Occurrence Working-Set Affinity**: O(N) top-K co-running affinity graph (eliminates the legacy O(N²) Markov blowup).
   - **Short-Term Session-Burst & Reuse-Interval Model (LIRS-style)**: Tracks whatever task working set you are actively using right now (2-hour active half-life) plus each app's natural inter-launch reuse interval and cold-boot core set — zero fixed clock or 9-to-5 schedule assumptions.
   - **Long-Term Aged Frequency & Runtime Habit Model**: Captures evergreen favorite applications across weeks using exponentially decayed launch frequency and active runtime.
   - **Online Hedge Meta-Learner + Closed-Loop Feedback**: Evaluates every real app launch out-of-sample (including real `mincore()` page-cache byte residency), shifts weight automatically to whichever experts best predict *your* habits, and uses per-app Bayesian calibration to suppress false positives.

2. **Zero-Thrash HDD Readahead Engine**:
   - **`mincore()` Page-Cache Residency Check**: Inspects RAM residency before any disk I/O (zero disk seeks!) — skips files already cached in RAM (`>= 95%` resident) so once spare RAM is warm, the HDD stays completely quiet.
   - **Automatic HDD vs SSD Detection (`/sys/dev/block/*/queue/rotational`)**: Uses a single elevator-sorted sequential stream on rotational HDDs (eliminating the legacy 30-process fork seek storm!).
   - **64-bit `FS_IOC_FIEMAP` Physical Extent Sorting**: Orders cold disk reads by physical platter LBA (fallback `FIBMAP` -> inode) and bridges small intra-file gaps (`<= 64 KB`) to minimize head seeks.
   - **Foreground Disk-Busy Yielding (`/proc/diskstats` & `/proc/pressure/io`)**: Immediately pauses/yields mid-batch whenever user disk activity spikes, plus smooth per-cycle cold I/O pacing (`iobudget = 32` MB/cycle).

3. **Smart Spare-RAM Budgeting & Value-Density Knapsack**:
   - Ranks files by **expected HDD latency saved per byte** (`prob * (10ms + len/100MB/s) / len^0.7`) rather than raw probability, maximizing real-world speedup per MB of spare RAM.
   - Respects `MemAvailable`, hard reserve (`memreserve = 256` MB), upper cap (`maxcachepct = 75%`), dirty writeback pressure, and Linux Memory PSI (`/proc/pressure/memory`).

4. **Real-Time Launch Capture & Modern Linux Paths**:
   - Uses Linux **Netlink Process Events (`CN_IDX_PROC` / `PROC_EVENT_EXEC`)** when permitted to record exact launch sequences with near-zero CPU, with automatic fallback to `/proc` polling.
   - Dynamically refreshes running app working sets, detects binary upgrades via inode/mtime, optionally tracks read-only asset files in `/proc/<pid>/fd`, and includes `/opt/`, `/var/lib/flatpak/`, `/snap/`, `/usr/`, `/home/` by default.
   - Crash-safe `fsync()` + atomic `rename()` state persistence (backward-compatible with `0.6.x` state files).

---

## Quick Build & Install

```bash
cd scripts
bash build.sh
```

Or compile and run the full unit + multi-week hit-rate simulation test suite directly:

```bash
cd preload-src
make test
make
```

Install as a systemd/OpenRC service:

```bash
sudo bash scripts/install.sh install
```

### Inspect Live Cache Hit-Rate Telemetry

Check your long-term hit rate, online expert weights, spare-RAM budget, and top predicted applications at any time:

```bash
sudo /usr/local/sbin/preload --stats
```

Or send `SIGUSR1` to the running daemon to dump stats to its log:

```bash
sudo kill -USR1 $(pidof preload)
```

---

## License

**GNU General Public License v2** — See [LICENSE](LICENSE).

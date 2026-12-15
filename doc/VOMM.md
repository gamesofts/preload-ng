# Adaptive Prediction Architecture (Preload-NG 2.0)

## 1. Online Multi-Expert Ensemble (`src/algorithm/adaptive.c`)

Preload-NG 2.0 replaces static heuristic bidding with an online **Multi-Expert Ensemble** designed to continuously improve cache hit rate over weeks and months of personal computer use.

Four specialized experts each output a calibrated probability $p_k(e) \in [0, 1)$ for every non-running executable $e$:

1. **Bounded Suffix-Tree VOMM (`src/algorithm/vomm.c`)**
   - Stores all observed launch suffixes of length $0 \dots 3$ (tree depth strictly bounded at `MAX_VOMM_DEPTH = 4`, node count capped at `MAX_VOMM_NODES = 8192`).
   - Uses **PPM-C escape-blended backoff** from longest matching suffix down to order-0 unigram popularity:
     $$e_u = \frac{d_u}{N_u + d_u}, \qquad P(c \mid u) = \frac{w(c)}{N_u + d_u}$$
   - Node weights decay exponentially with active runtime half-life (`halflifedays`, default 14 days), pruning obsolete branches automatically.

2. **Sparse Co-Occurrence Working-Set Affinity (`exe->cooccurs`)**
   - Tracks up to 32 strongest co-launched partners per running executable ($O(N)$ memory/time instead of $O(N^2)$ pairwise Markov matrices).
   - Combines evidence across currently running executables via smoothed Noisy-OR.

3. **Short-Term Session-Burst & Reuse-Interval Model (`exe->burst_score`, `exe->ema_reuse_interval`, `exe->boot_score`)**
   - Completely independent of wall-clock hours or fixed human schedules.
   - Tracks continuous-time short-term task heat (2-hour active half-life) to capture the active project/task working set at any hour, combined with LIRS-style inter-launch reuse readiness ($\Delta t / \tau_e$) and cold-boot session launch affinity.

4. **Long-Term Aged Frequency & Runtime Habit Model (`exe->launch_score`, `exe->time`)**
   - Captures evergreen favorites over weeks using exponentially decayed launch frequency (`halflifedays`, default 14 days) blended with cumulative active runtime.

### Online Hedge Meta-Learner & Closed-Loop Calibration

Whenever an executable $e$ actually launches (before updating any expert with $e$):

1. **Out-of-Sample Hit Measurement**: Records launch hit/miss AND real byte-level Linux page-cache residency via `mincore()` into persistent lifetime and rolling EMA telemetry.
2. **Hedge Weight Update**: Computes regularized log-loss $\ell_k = -\ln(\max(p_k(e), 0.005))$ per expert and updates ensemble weights via multiplicative weights:
   $$w_k \leftarrow w_k \cdot \exp(-\eta (\ell_k - \min_j \ell_j))$$
   with minimum exploration floor $w_k \ge 0.06$ and renormalization $\sum w_k = 1$.
3. **Bayesian False-Positive Suppression**: Tracks decayed `prefetch_hits` and `prefetch_misses` per executable, scaling raw ensemble probability by a bounded Beta(2, 1) posterior multiplier so chronic false alarms are down-weighted while reliable hits are promoted.

## 2. Value-Density Knapsack & HDD-Safe Execution (`prophet.c`, `readahead.c`, `disk.c`)

- Map need probability aggregates across non-running executables using learned per-file `exemap->prob`:
  $$P(m) = 1 - \prod_{e \ni m} (1 - P(e) \cdot \text{exemap\_prob}(e, m))$$
- Maps are ranked by expected HDD cold-load latency saved per byte:
  $$\text{score}(m) = \frac{P(m) \cdot \left(10\text{ ms} + \frac{\text{len}(m)}{100\text{ MB/s}}\right)}{\max(\text{len}(m), 64\text{ KiB})^{0.7}}$$
- Before issuing any disk read, `preload_measure_residency()` inspects the Linux page cache with `mincore()` (zero disk I/O), skipping ranges already $\ge 95\%$ resident.
- Remaining cold ranges are capped by `iobudget` (MB/cycle), sorted by 64-bit `FS_IOC_FIEMAP` physical disk offset on rotational HDDs, merged across small gaps ($\le 64\text{ KiB}$), and streamed sequentially at `IOPRIO_CLASS_IDLE` while yielding immediately if `/proc/diskstats` or `/proc/pressure/io` shows foreground disk contention.

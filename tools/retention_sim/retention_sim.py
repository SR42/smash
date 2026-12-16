#!/usr/bin/env python3
"""Offline replay of smash retention policies over a SMASH_RETENTION_TRACE trace.

See docs/ADAPTIVE_RETENTION.md for the model. In short:

Trace. Collected with a 1 s cold timeout, no refault back-off and no prefetch
(tools/retention_sim/README.md), so every page that goes ~2 s without a write
is compressed and its next access of ANY kind (read or write) shows up as a
refault. Phase 1 also logs the start of every write run on a traced resident
page. Per page this gives a timeline of
  READ  instants   (read refaults: accesses the compressor cannot see while
                    the page is resident: uffd-wp tracks writes only)
  WRITE intervals  (write runs; always visible)
  FREE  instants   (page released)
and the content of every idle gap (blob bytes, snapshot hash, bucket).

Replay. A policy decides, per resident page, how long after its last VISIBLE
access (write, or the restore of a refault) to compress it. Reads on a
resident page do not reset the policy's clock (as in the real system under
uffd-wp without the idle bitmap); a read on a compressed page is a refault.
Each compression costs c_comp(bucket) compressor CPU, each refault c_fault
(decompress + fault service on the application thread); a compressed page
saves (4096 - blob) bytes until it is refaulted or freed.

Objective. J(lambda) = CPU_s + lambda * M, where M is the memory held
uncompressed that the oracle could have compressed (GiB*s): lambda is the
price of memory in CPU-seconds per GiB-second. Oracle: knows every access
(reads included); compresses a gap at its start iff lambda*m*g > c.

usage: retention_sim.py TRACE --window W0:W1 [--policies ...] [--json OUT]
"""
import argparse, bisect, heapq, json, math, sys
from collections import defaultdict

import numpy as np

EV = np.dtype([("t", "<u4"), ("page", "<u4"), ("type", "u1"), ("idle", "u1"),
               ("bucket", "<u2"), ("blob", "<u4"), ("hash", "<u4"), ("aux", "<u4")])
C, RR, RW, PF, SD, RS, FR, WR, FRR = 1, 2, 3, 4, 5, 6, 7, 8, 9
READ, WRITE, FREE = 0, 1, 2
PAGE = 4096.0
GIB = float(1 << 30)


# ── trace -> per-page timelines ───────────────────────────────────────────
class Page:
    __slots__ = ("elems", "ct", "cblob", "chash", "cbucket", "bucket", "rr")

    def __init__(self):
        self.elems = []   # (t_start, t_end, kind)
        self.ct = []      # trace compress times (s)
        self.cblob = []
        self.chash = []
        self.cbucket = []
        self.bucket = 0xffff
        self.rr = set()   # start times of read refaults

    def content(self, t):
        """(blob, hash, bucket) of the page's content at time t (no write since)."""
        i = bisect.bisect_right(self.ct, t) - 1
        if i < 0:
            i = 0
        if not self.ct:
            return 512.0, 0, self.bucket
        return self.cblob[i], self.chash[i], self.cbucket[i]


def load(path, tick):
    ev = np.fromfile(path, dtype=EV)
    if len(ev) == 0:
        sys.exit("empty trace")
    order = np.lexsort((ev["t"], ev["page"]))
    ev = ev[order]
    t_end = float(ev["t"].max()) / 1000.0
    pages = {}
    codec = defaultdict(list)
    pg = ev["page"]; ty = ev["type"]; tt = ev["t"].astype(np.float64) / 1000.0
    idle = ev["idle"].astype(np.float64) * tick
    bk = ev["bucket"]; blob = ev["blob"].astype(np.float64); hs = ev["hash"]; aux = ev["aux"]
    bounds = np.flatnonzero(np.diff(pg)) + 1
    starts = np.r_[0, bounds]; ends = np.r_[bounds, len(ev)]
    n_c = 0
    for s0, s1 in zip(starts, ends):
        P = Page()
        open_s = None       # start of the open activity interval
        open_kind = None    # READ: began with a read refault (writes extend it)
        open_end = None
        el = P.elems

        def close(end_hint):
            nonlocal open_s, open_kind, open_end
            if open_s is None:
                return
            e = max(open_s, end_hint if end_hint is not None else open_s)
            # the restore's own write shows up in the first Phase 1 scan after
            # a read refault (<= 1 tick later): still a read
            if open_kind == READ and e - open_s < 1.6 * tick:
                el.append((open_s, open_s, READ))
            else:
                el.append((open_s, e, WRITE))
            open_s = None

        for i in range(s0, s1):
            k = ty[i]; t = tt[i]
            if k == C:
                last = t - idle[i]
                if open_s is None:
                    # a page life starting here (first trace event, or after a free)
                    if not el or el[-1][2] == FREE or el[-1][1] < last - 1e-9:
                        el.append((last, last, WRITE))
                else:
                    close(last)
                P.ct.append(t); P.cblob.append(blob[i]); P.chash.append(int(hs[i]))
                b = int(bk[i]); P.cbucket.append(b); P.bucket = b
                codec[b].append(float(aux[i]))
                n_c += 1
            elif k == WR:
                if open_s is not None:
                    close(t - idle[i])
                open_s, open_kind = t, WRITE
            elif k == RR:
                close(None)
                open_s, open_kind = t, READ
                P.rr.add(t)
            elif k in (RW, SD, RS):
                close(None)
                open_s, open_kind = t, WRITE
            elif k in (FR, FRR):
                close(t)
                el.append((t, t, FREE))
            # PF: prefetch is off in trace runs; ignore
        if open_s is not None:
            close(t_end)  # still active (never idle long enough) until the end
        el.sort()
        pages[int(pg[s0])] = P
    codec_mean = {b: float(np.mean(v)) for b, v in codec.items()}
    return pages, t_end, codec_mean, n_c, len(ev)


# ── cost model ────────────────────────────────────────────────────────────
class Costs:
    def __init__(self, a, codec_mean):
        self.fixed = a.c_comp_fixed_us * 1e-6
        self.codec = codec_mean
        self.fault = a.c_fault_us * 1e-6
        self.verify = a.c_verify_us * 1e-6

    def comp(self, b):
        return self.fixed + self.codec.get(b, 3.0) * 1e-6

    def codec_s(self, b):
        return self.codec.get(b, 3.0) * 1e-6


# ── policies ──────────────────────────────────────────────────────────────
class Policy:
    """Base: master's cold floor + refault back-off + TAP (SMASH_AGE_ORDER=3)."""
    name = "master"
    # Refault probation (TAP): a restored page restarts its cold count at the
    # cooling-close threshold, getColdTicks()/2, i.e. floor/2 for a floor set
    # by SMASH_COLD_TIMEOUT_SEC. A policy that moves the floor by other means
    # keeps the default 5 (cool_ticks=5).
    restore_win = 3.0  # restore mark (ticks)

    def __init__(self, floor=10.0, window=None, backoff=True, cap=200.0, cool_ticks=None):
        self.floor = floor
        self.tap = float(int(floor) // 2) if cool_ticks is None else float(cool_ticks)
        self.window = floor if window is None else window
        self.backoff = backoff
        self.cap = cap
        self.rc = defaultdict(int)
        self.bref = defaultdict(lambda: [0.0, 0.0, 0])  # refaults, thrash, epoch

    def label(self):
        return "%s:T%g:W%g%s" % (self.name, self.floor, self.window, "" if self.backoff else ":nobo")

    def _bucket(self, b, t):
        e = self.bref[b]
        ep = int(t // 16)
        if ep > e[2]:
            sh = ep - e[2]
            e[0] = math.floor(e[0] / (2 ** sh)); e[1] = math.floor(e[1] / (2 ** sh)); e[2] = ep
        return e

    def bias(self, b, t):
        e = self._bucket(b, t)
        return 1 if (e[1] >= 8 and e[1] * 100 >= e[0] * 50) else 0

    def base_floor(self, p, b, t):
        return self.floor

    def wait(self, p, b, t):
        f = self.base_floor(p, b, t)
        if not self.backoff:
            return f + 1
        sh = min(6, self.rc[p] + self.bias(b, t))
        return max(f + 1, min(self.cap, f * (1 << sh)))

    def thrash_window(self, p, b, t):
        return self.window

    def on_compress(self, p, b, t, m):
        pass

    def on_end(self, p, b, t, d, refault, m):
        """Compressed interval of page p ended after d seconds (refault or free)."""
        if not self.backoff:
            return
        rc = self.rc[p]
        w = self.thrash_window(p, b, t)
        # decay while compressed (decayCompressedRecompressCount)
        if rc > 0:
            base = w if w else 8
            a = 1
            dd = int(min(d, 255))
            while rc > 0 and a <= dd:
                start = min(100, base * (1 << min(rc, 8)))
                if a >= start and (a - start) % 8 == 0:
                    rc -= 1
                a += 1
            if d >= 255:
                rc = 0
        if refault:
            e = self._bucket(b, t)
            e[0] += 1
            if d < w:
                e[1] += 1
                rc = min(255, rc + 1)
        self.rc[p] = rc

    def on_free(self, p):
        self.rc.pop(p, None)

    def tick(self, t, stats):
        pass


class Fixed(Policy):
    name = "fixed"


class BreakEvenWindow(Policy):
    """Light option: master's cold floor and back-off, but a refault is thrash
    iff the compression did not pay for itself: the page stayed compressed for
    less than its bucket's break-even time B_b = c_b / (lambda * m_b)."""
    name = "bewin"

    def __init__(self, lam, costs, wmin=10.0, wmax=120.0, **kw):
        super().__init__(**kw)
        self.wmin = wmin
        self.lam = lam / GIB
        self.costs = costs
        self.wmin, self.wmax = wmin, wmax
        self.m = defaultdict(lambda: 3000.0)

    def label(self):
        return "bewin:T%g:lam%g:min%g:cool%g" % (self.floor, self.lam * GIB, self.wmin, self.tap)

    def on_compress(self, p, b, t, m):
        self.m[b] = 0.97 * self.m[b] + 0.03 * m

    def thrash_window(self, p, b, t):
        B = (self.costs.comp(b) + self.costs.fault) / (self.lam * max(self.m[b], 64.0))
        return max(self.wmin, min(self.wmax, B))


class Ski(Policy):
    """Deterministic ski rental per bucket: wait B_b = c_b / (lambda * m_b)
    after the last visible access, then compress. No back-off."""
    name = "ski"

    def __init__(self, lam, costs, tmin=2.0, tmax=240.0, **kw):
        super().__init__(backoff=False, **kw)
        self.lam = lam / GIB
        self.costs = costs
        self.tmin, self.tmax = tmin, tmax
        self.m = defaultdict(lambda: 3000.0)

    def label(self):
        return "ski:lam%g" % (self.lam * GIB)

    def on_compress(self, p, b, t, m):
        self.m[b] = 0.97 * self.m[b] + 0.03 * m

    def wait(self, p, b, t):
        B = (self.costs.comp(b) + self.costs.fault) / (self.lam * max(self.m[b], 64.0))
        return max(self.tmin, min(self.tmax, B))


class SkiBackoff(Ski):
    """Ski rental base wait plus master's per-page back-off with the
    break-even window as the thrash window."""
    name = "skibo"

    def __init__(self, lam, costs, **kw):
        super().__init__(lam, costs, **kw)
        self.backoff = True

    def label(self):
        return "skibo:lam%g" % (self.lam * GIB)

    def wait(self, p, b, t):
        B = Ski.wait(self, p, b, t)
        sh = min(6, self.rc[p] + self.bias(b, t))
        return max(B, min(self.cap, B * (1 << sh)))

    def thrash_window(self, p, b, t):
        return Ski.wait(self, p, b, t)


class AIMD(Policy):
    """Per-bucket AIMD on the cold timeout: a refault before break-even
    doubles T_b; a compression that paid (no refault before break-even)
    takes `dec` seconds off. Master's back-off off (the controller is it)."""
    name = "aimd"

    def __init__(self, lam, costs, t0=10.0, tmin=5.0, tmax=200.0, inc=2.0, dec=1.0, **kw):
        super().__init__(backoff=False, **kw)
        self.lam = lam / GIB
        self.costs = costs
        self.T = defaultdict(lambda: t0)
        self.tmin, self.tmax, self.inc, self.dec = tmin, tmax, inc, dec

    def label(self):
        return "aimd:lam%g:min%g" % (self.lam * GIB, self.tmin)

    def wait(self, p, b, t):
        return self.T[b]

    def on_end(self, p, b, t, d, refault, m):
        B = (self.costs.comp(b) + (self.costs.fault if refault else 0)) / (self.lam * max(m, 64.0))
        if refault and d < B:
            self.T[b] = min(self.tmax, self.T[b] * self.inc)
        else:
            self.T[b] = max(self.tmin, self.T[b] - self.dec)


class PayFloor(Policy):
    """Per-page two-sided rule on top of master: a page whose last compression
    paid for itself (stayed compressed >= W, or was freed / still compressed)
    gets the low floor T_low; a fresh page T0; one that did not pay backs off
    (master's doubling with thrash window W)."""
    name = "pay"

    def __init__(self, t_low, floor=10.0, window=30.0, **kw):
        super().__init__(floor=floor, window=window, cool_ticks=5, **kw)
        self.t_low = t_low
        self.paid = {}

    def label(self):
        return "pay:T%g:low%g:W%g" % (self.floor, self.t_low, self.window)

    def base_floor(self, p, b, t):
        return self.t_low if self.paid.get(p) else self.floor

    def on_end(self, p, b, t, d, refault, m):
        super().on_end(p, b, t, d, refault, m)
        self.paid[p] = (not refault) or d >= self.window

    def on_free(self, p):
        super().on_free(p)
        self.paid.pop(p, None)


class BucketTwoLevel(Policy):
    """Lighter option: per bucket, a short or a long cold floor, chosen from
    the bucket's recent refault intervals: long when at least `theta` of its
    recent compressions ended in a refault within W (did not pay)."""
    name = "two"

    def __init__(self, t_short, t_long, theta=0.5, window=30.0, **kw):
        super().__init__(floor=t_short, window=window, cool_ticks=5, **kw)
        self.t_short, self.t_long, self.theta = t_short, t_long, theta
        self.cnt = defaultdict(lambda: [0.0, 0.0, 0])  # unpaid, total, epoch

    def label(self):
        return "two:%g/%g:th%g:W%g" % (self.t_short, self.t_long, self.theta, self.window)

    def _c(self, b, t):
        e = self.cnt[b]
        ep = int(t // 32)
        if ep > e[2]:
            sh = ep - e[2]
            e[0] /= 2 ** sh; e[1] /= 2 ** sh; e[2] = ep
        return e

    def base_floor(self, p, b, t):
        e = self._c(b, t)
        return self.t_long if (e[1] >= 16 and e[0] >= self.theta * e[1]) else self.t_short

    def on_end(self, p, b, t, d, refault, m):
        super().on_end(p, b, t, d, refault, m)
        e = self._c(b, t)
        e[1] += 1
        if refault and d < self.window:
            e[0] += 1


class PIBudget(Policy):
    """Global PI controller of the cold floor toward a CPU budget (compressor
    + fault CPU as a fraction of one core), master back-off kept."""
    name = "pi"

    def __init__(self, budget, kp=0.5, ki=0.1, period=10.0, fmin=5.0, fmax=120.0, **kw):
        super().__init__(**kw)
        self.budget = budget
        self.kp, self.ki, self.period = kp, ki, period
        self.fmin, self.fmax = fmin, fmax
        self.integ = 0.0
        self.last_t = None
        self.last_cpu = 0.0
        self.floor_log = []

    def label(self):
        return "pi:budget%g" % self.budget

    def base_floor(self, p, b, t):
        return self.floor

    def thrash_window(self, p, b, t):
        return self.floor

    def tick(self, t, stats):
        if self.last_t is None:
            self.last_t, self.last_cpu = t, stats["cpu_all"]
            return
        if t - self.last_t < self.period:
            return
        rate = (stats["cpu_all"] - self.last_cpu) / (t - self.last_t)
        e = (rate - self.budget) / self.budget
        e = max(-1.0, min(1.0, e))
        self.integ = max(-5.0, min(5.0, self.integ + e))
        self.floor = max(self.fmin, min(self.fmax, 10.0 * math.exp(self.kp * e + self.ki * self.integ)))
        self.window = self.floor
        self.floor_log.append((t, self.floor))
        self.last_t, self.last_cpu = t, stats["cpu_all"]


class Quant(Policy):
    """Learned (distribution) ski rental per bucket: from the bucket's recent
    compressions (time compressed d, refault or not, m) choose T_b in a grid to
    minimise sum [d > T'-T] (c - lambda m (d - (T'-T))); every 16th
    compression probes T_b/2 so shorter timeouts stay observable."""
    name = "quant"
    GRID = [5, 7, 10, 15, 20, 30, 45, 60, 90, 120, 180]

    def __init__(self, lam, costs, t0=10.0, **kw):
        super().__init__(backoff=False, **kw)
        self.lam = lam / GIB
        self.costs = costs
        self.T = defaultdict(lambda: t0)
        self.hist = defaultdict(list)
        self.n = defaultdict(int)
        self.used = {}

    def label(self):
        return "quant:lam%g" % (self.lam * GIB)

    def wait(self, p, b, t):
        self.n[b] += 1
        T = self.T[b]
        if self.n[b] % 16 == 0:
            T = max(5.0, T / 2)
        self.used[p] = T
        return T

    def on_end(self, p, b, t, d, refault, m):
        T = self.used.get(p, self.T[b])
        h = self.hist[b]
        h.append((d + T, refault, m))   # gap length since the last visible access
        if len(h) > 512:
            del h[:len(h) - 512]
        if len(h) >= 32 and self.n[b] % 8 == 0:
            arr = np.array(h)
            g, r, mm = arr[:, 0], arr[:, 1], arr[:, 2]
            cc = self.costs.comp(b)
            best, bc = None, None
            for T2 in self.GRID:
                sel = g > T2
                cost = (sel * (cc + r * self.costs.fault)).sum() - self.lam * (sel * mm * (g - T2)).sum()
                if bc is None or cost < bc:
                    best, bc = T2, cost
            self.T[b] = float(best)


# ── kept-blob controllers (on top of any policy) ──────────────────────────
class Keep:
    """none / all (SMASH_KEEP_BLOB: static cap max(32 MiB, heap/16)) / adaptive."""

    def __init__(self, mode, lam, costs, cap_bytes):
        self.mode = mode
        self.lam = lam / GIB
        self.costs = costs
        self.cap = cap_bytes
        self.held = 0.0
        self.st = defaultdict(lambda: [1.0, 1.0, 20.0, 400.0])  # hits, tries, hold s, blob

    def want(self, b, blob):
        if self.mode == "none":
            return False
        if self.held + blob > self.cap:
            return False
        if self.mode == "all":
            return True
        h, n, hold, bl = self.st[b]
        gain = (h / n) * (self.costs.codec_s(b) - self.costs.verify) - (1 - h / n) * self.costs.verify
        cost = self.lam * bl * hold
        explore = (int(n) % 32 == 0)
        return gain > cost or explore

    def outcome(self, b, hit, hold, blob):
        s = self.st[b]
        a = 0.05
        s[0] = (1 - a) * s[0] + a * (1.0 if hit else 0.0)
        s[1] = (1 - a) * s[1] + a * 1.0
        s[2] = (1 - a) * s[2] + a * hold
        s[3] = (1 - a) * s[3] + a * blob


# ── the replay ────────────────────────────────────────────────────────────
def replay(pages, t_end, win, pol, costs, keep=None):
    w0, w1 = win
    stats = {"comp": 0, "fault": 0, "freed_comp": 0, "cpu_comp": 0.0, "cpu_fault": 0.0,
             "saved": 0.0, "cpu_all": 0.0, "keep_hits": 0, "keep_tries": 0, "keep_wdrop": 0,
             "keep_cpu_saved": 0.0, "keep_held": 0.0, "thrash10": 0, "comp_ge3": 0}
    ncomp_page = defaultdict(int)
    # state per page
    mode = {}          # 0 res, 1 comp, 2 dead
    clock = {}         # resident: last visible access (end)
    credit = {}
    restore_t = {}
    ver = defaultdict(int)
    ctime = {}
    cinfo = {}         # (m, hash, bucket, blob)
    kept = {}          # p -> (t, hash, blob, bucket)
    kept_armed = set() # kept pages whose restore write has been seen
    heap = []
    stream = []
    for p, P in pages.items():
        for (a, b, k) in P.elems:
            stream.append((a, p, b, k))
    stream.sort()

    def inwin(t):
        return w0 <= t <= w1

    def overlap(a, b):
        return max(0.0, min(b, w1) - max(a, w0))

    def schedule(p, now):
        P = pages[p]
        w = pol.wait(p, P.bucket, now) - credit.get(p, 0.0)
        c = clock[p] + max(1.0, w)
        ver[p] += 1
        heapq.heappush(heap, (c, p, ver[p]))

    def do_compress(c, p):
        P = pages[p]
        blob, h, b = P.content(c)
        m = PAGE - blob
        mode[p] = 1
        ctime[p] = c
        cinfo[p] = (m, h, b, blob)
        cost = costs.comp(b)
        if keep is not None and p in kept:
            kept_armed.discard(p)
            kt, kh, kb, kbk = kept.pop(p)
            keep.held -= kb
            hold = c - kt
            hit = (kh == h)
            if inwin(c):
                stats["keep_tries"] += 1
                stats["keep_held"] += kb * overlap(kt, c)
                if hit:
                    stats["keep_hits"] += 1
                    stats["keep_cpu_saved"] += costs.codec_s(b) - costs.verify
                else:
                    stats["keep_cpu_saved"] -= costs.verify
            keep.outcome(b, hit, hold, kb)
            if hit:
                cost -= costs.codec_s(b) - costs.verify
            else:
                cost += costs.verify
        stats["cpu_all"] += cost
        if inwin(c):
            stats["comp"] += 1
            stats["cpu_comp"] += cost
            ncomp_page[p] += 1
        pol.on_compress(p, b, c, m)

    def flush(t):
        while heap and heap[0][0] <= t:
            c, p, v = heapq.heappop(heap)
            if v != ver[p] or mode.get(p) != 0:
                continue
            do_compress(c, p)

    next_tick = 0.0
    for (a, p, b_end, kind) in stream:
        flush(a)
        while next_tick <= a:
            pol.tick(next_tick, stats)
            next_tick += 1.0
        P = pages[p]
        md = mode.get(p, 2)
        if md == 2:
            if kind == FREE:
                continue
            mode[p] = 0
            clock[p] = b_end
            credit[p] = 0.0
            schedule(p, a)
            continue
        if md == 0:
            if kind == READ:
                continue      # invisible on a resident page
            if kind == FREE:
                mode[p] = 2; ver[p] += 1
                pol.on_free(p)
                if p in kept:
                    kept_armed.discard(p)
                    keep.held -= kept.pop(p)[2]
                continue
            clock[p] = b_end
            credit[p] = pol.tap if (b_end - restore_t.get(p, -1e9)) < pol.restore_win else 0.0
            if keep is not None and p in kept and p not in kept_armed:
                kept_armed.add(p)   # #193 kept_armed_: skip the restore's own write
            elif keep is not None and p in kept:
                # #193's dropKeptOnWrite: a write seen by Phase 1 releases it
                kept_armed.discard(p)
                kt, kh, kb, kbk = kept.pop(p)
                keep.held -= kb
                if inwin(a):
                    stats["keep_tries"] += 1; stats["keep_wdrop"] += 1
                    stats["keep_held"] += kb * overlap(kt, a)
                keep.outcome(kbk, False, a - kt, kb)
            schedule(p, a)
            continue
        # compressed: this access is a refault (or the page is freed)
        m, h, b, blob = cinfo[p]
        d = a - ctime[p]
        stats["saved"] += m * overlap(ctime[p], a)
        if kind == FREE:
            if inwin(a):
                stats["freed_comp"] += 1
            pol.on_end(p, b, a, d, False, m)
            pol.on_free(p)
            mode[p] = 2; ver[p] += 1
            continue
        cf = costs.fault
        stats["cpu_all"] += cf
        if inwin(a):
            stats["fault"] += 1
            stats["cpu_fault"] += cf
            if d < 10:
                stats["thrash10"] += 1
        pol.on_end(p, b, a, d, True, m)
        mode[p] = 0
        restore_t[p] = a
        clock[p] = b_end
        credit[p] = pol.tap if (b_end - a) < pol.restore_win else 0.0
        if keep is not None and (kind == READ or a in P.rr) and blob > 0 and keep.want(b, blob):
            kept[p] = (a, h, blob, b)
            kept_armed.discard(p)
            keep.held += blob
        schedule(p, a)
    flush(t_end)
    for p, md in mode.items():
        if md == 1:
            stats["saved"] += cinfo[p][0] * overlap(ctime[p], t_end)
    for p, k in kept.items():
        stats["keep_held"] += k[2] * overlap(k[0], t_end)
    W = (min(w1, t_end) - w0)
    stats["saved_mib"] = stats["saved"] / W / (1 << 20)
    stats["keep_held_mib"] = stats["keep_held"] / W / (1 << 20)
    stats["cpu_s"] = stats["cpu_comp"] + stats["cpu_fault"]
    stats["comp_ge3"] = sum(n for n in ncomp_page.values() if n >= 3)
    return stats


def oracle(pages, t_end, win, lam, costs, delay=0.0):
    """Offline bound. Knows every access; per true gap g (content m) compresses
    at gap start + delay iff lambda*m*(g-delay) > c. Returns totals and M_all
    (GiB*s of compressible memory in the window), so J_policy can be formed."""
    w0, w1 = win
    lam_b = lam / GIB
    res = {"comp": 0, "fault": 0, "cpu_s": 0.0, "saved": 0.0, "M_all": 0.0}
    for p, P in pages.items():
        el = P.elems
        for i in range(len(el)):
            a, e, k = el[i]
            if k == FREE:
                continue
            if i + 1 < len(el):
                n_a, _, n_k = el[i + 1]
                ends_access = n_k != FREE
            else:
                n_a, ends_access = t_end, False
            g0, g1 = e, n_a
            if g1 <= g0:
                continue
            blob, h, b = P.content(g0 + 1e-6)
            m = PAGE - blob
            ov_all = max(0.0, min(g1, w1) - max(g0, w0))
            res["M_all"] += m * ov_all
            c = costs.comp(b) + (costs.fault if ends_access else 0.0)
            gs = g0 + delay
            ov = max(0.0, min(g1, w1) - max(gs, w0))
            if g1 > gs and lam_b * m * (g1 - gs) > c:
                if w0 <= gs <= w1:
                    res["comp"] += 1
                    res["cpu_s"] += costs.comp(b)
                    if ends_access and n_a <= w1:
                        res["fault"] += 1
                        res["cpu_s"] += costs.fault
                res["saved"] += m * ov
    W = (min(w1, t_end) - w0)
    res["saved_mib"] = res["saved"] / W / (1 << 20)
    return res


def J(stats, lam, M_all):
    """CPU + lambda * (compressible memory held uncompressed), GiB*s."""
    return stats["cpu_s"] + lam * (M_all - stats["saved"]) / GIB


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("trace")
    ap.add_argument("--window", default="0:1e9", help="W0:W1 seconds of trace time to account")
    ap.add_argument("--tick", type=float, default=1.0)
    ap.add_argument("--c-comp-fixed-us", type=float, default=12.0,
                    help="per-compression compressor CPU besides the codec (snapshot, store, protect)")
    ap.add_argument("--c-fault-us", type=float, default=14.0,
                    help="decompress + fault service on the application thread")
    ap.add_argument("--c-verify-us", type=float, default=1.5,
                    help="kept-blob reuse check (decode + compare)")
    ap.add_argument("--lams", default="0.03,0.06,0.125,0.25,0.5,1,2,4")
    ap.add_argument("--policies", default="all")
    ap.add_argument("--keep-cap-mib", type=float, default=32.0)
    ap.add_argument("--json")
    ap.add_argument("--label", default="")
    ap.add_argument("--jobs", type=int, default=1)
    a = ap.parse_args()
    w0, w1 = (float(x) for x in a.window.split(":"))
    pages, t_end, codec_mean, n_c, n_ev = load(a.trace, a.tick)
    win = (w0, min(w1, t_end))
    costs = Costs(a, codec_mean)
    lams = [float(x) for x in a.lams.split(",")]
    allc = [v for v in codec_mean.values()]
    info = {"label": a.label, "events": n_ev, "trace_compressions": n_c, "pages": len(pages),
            "t_end": t_end, "window": list(win), "codec_us_mean": float(np.mean(allc)) if allc else None,
            "c_comp_fixed_us": a.c_comp_fixed_us, "c_fault_us": a.c_fault_us}
    print(json.dumps(info), flush=True)

    jobs = []
    sel = a.policies
    def want(n):
        parts = sel.split(","); return n in parts or ("all" in parts and n != "grid")
    if want("master"):
        for W in (10, 15, 20, 30, 45, 60, 90):
            jobs.append(("master", dict(floor=10.0, window=float(W)), None))
    if want("fixed"):
        for T in (5, 7, 15, 20, 30, 45, 60, 90, 120):
            jobs.append(("fixed", dict(floor=float(T)), None))
        for T in (5, 10, 20, 30, 60):
            jobs.append(("fixed", dict(floor=float(T), backoff=False), None))
    for lam in lams:
        if want("bewin"):
            for T in (5, 6, 7, 10):
                for cool in ((None, 5) if T != 10 else (None,)):
                    jobs.append(("bewin", dict(lam=lam, floor=float(T), wmin=float(T), cool_ticks=cool), None))
        if want("ski"):
            jobs.append(("ski", dict(lam=lam), None))
        if want("skibo"):
            jobs.append(("skibo", dict(lam=lam), None))
        if want("aimd"):
            jobs.append(("aimd", dict(lam=lam), None))
        if want("quant"):
            jobs.append(("quant", dict(lam=lam), None))
    if want("pi"):
        for bud in (0.02, 0.04, 0.06, 0.08, 0.12):
            jobs.append(("pi", dict(budget=bud), None))
    if want("grid"):
        # cold floor x thrash window, with master's back-off
        for T in (5, 6, 7, 8, 10, 12):
            for W in (10, 20, 30, 45, 60, 90, 120):
                if T == 10 and W in (10, 15, 20, 30, 45, 60, 90):
                    continue
                jobs.append(("master", dict(floor=float(T), window=float(W)), None))
    if want("pay"):
        for lo in (3, 5, 7):
            for W in (20, 30, 45, 60):
                jobs.append(("pay", dict(t_low=float(lo), window=float(W)), None))
    if want("two"):
        for ts, tl in ((5, 30), (7, 30), (10, 30), (7, 60), (10, 60)):
            for th in (0.3, 0.5):
                for W in (10, 30):
                    jobs.append(("two", dict(t_short=float(ts), t_long=float(tl), theta=th, window=float(W)), None))
    if want("keep"):
        for lam in lams:
            for km in ("all", "adaptive"):
                jobs.append(("master", dict(floor=10.0, window=10.0), (km, lam)))
        jobs.append(("master", dict(floor=10.0, window=10.0), ("none", 1.0)))
        # sanity: close to the trace's own policy, so kept blobs should hit
        jobs.append(("fixed", dict(floor=1.0, backoff=False), ("all", 1.0)))
        for T, W in ((10, 30), (10, 60), (7, 45)):
            jobs.append(("master", dict(floor=float(T), window=float(W)), ("all", 1.0)))

    global G
    G = (pages, t_end, win, costs, a)
    if a.jobs > 1:
        import multiprocessing as mp
        with mp.get_context("fork").Pool(a.jobs) as pool:
            outs = pool.map(run_job, jobs)
    else:
        outs = [run_job(j) for j in jobs]
    results = {"info": info, "runs": [], "oracle": {}}
    for st in outs:
        results["runs"].append(st)
        keep = ":keep-" in st["label"]
        print("%-34s comp=%8d fault=%8d cpu=%7.2fs saved=%8.1f MiB thrash10=%7d comp_ge3=%5.1f%%%s" % (
            st["label"], st["comp"], st["fault"], st["cpu_s"], st["saved_mib"], st["thrash10"],
            100.0 * st["comp_ge3"] / max(1, st["comp"]),
            (" keep hits=%d/%d wdrop=%d cpu_saved=%.3fs held=%.1fMiB" % (st["keep_hits"], st["keep_tries"], st["keep_wdrop"],
             st["keep_cpu_saved"], st["keep_held_mib"])) if keep else ""), flush=True)
    finish(results, pages, t_end, win, lams, costs, a)


G = None


def build(kind, kw, costs):
        if kind == "master":
            return Policy(**kw)
        if kind == "fixed":
            p = Fixed(**kw); return p
        if kind == "bewin":
            return BreakEvenWindow(kw["lam"], costs, wmin=kw["wmin"], floor=kw["floor"],
                                   cool_ticks=kw["cool_ticks"])
        if kind == "ski":
            return Ski(kw["lam"], costs)
        if kind == "skibo":
            return SkiBackoff(kw["lam"], costs)
        if kind == "aimd":
            return AIMD(kw["lam"], costs)
        if kind == "quant":
            return Quant(kw["lam"], costs)
        if kind == "pi":
            return PIBudget(kw["budget"])
        if kind == "pay":
            return PayFloor(**kw)
        if kind == "two":
            return BucketTwoLevel(**kw)
        raise ValueError(kind)


def run_job(job):
    pages, t_end, win, costs, a = G
    kind, kw, kp = job
    pol = build(kind, kw, costs)
    keep = None
    lab = pol.label()
    if kp:
        km, lam = kp
        cap = a.keep_cap_mib * (1 << 20)
        keep = Keep(km, lam, costs, cap if km == "all" else 1e18)
        lab += ":keep-%s:lam%g" % (km, lam)
    st = replay(pages, t_end, win, pol, costs, keep)
    st["label"] = lab
    if kind == "pi":
        st["floor_log"] = pol.floor_log
    return st


def run_oracle(job):
    pages, t_end, win, costs, a = G
    lam, dly = job
    return oracle(pages, t_end, win, lam, costs, dly)


def finish(results, pages, t_end, win, lams, costs, a):
    ojobs = [(lam, dly) for lam in lams for dly in (0.0, 2.0)]
    if a.jobs > 1:
        import multiprocessing as mp
        with mp.get_context("fork").Pool(min(a.jobs, len(ojobs))) as pool:
            outs = pool.map(run_oracle, ojobs)
    else:
        outs = [run_oracle(j) for j in ojobs]
    for (lam, dly), o in zip(ojobs, outs):
        results["oracle"]["%g:%g" % (lam, dly)] = o
    for lam in lams:
        o = results["oracle"]["%g:0" % lam]
        M = o["M_all"]
        jo = J(o, lam, M)
        rows = []
        for st in results["runs"]:
            if ":keep-" in st["label"]:
                continue
            rows.append((J(st, lam, M) / jo if jo > 0 else float("nan"), st["label"]))
        rows.sort()
        best = ", ".join("%s %.3f" % (l, r) for r, l in rows[:6])
        mref = [r for r, l in rows if l == "master:T10:W10"]
        print("lambda=%-6g oracle: comp=%d fault=%d cpu=%.2fs saved=%.1f MiB  J=%.2f | ratio master %.3f | best: %s" % (
            lam, o["comp"], o["fault"], o["cpu_s"], o["saved_mib"], jo, mref[0] if mref else float("nan"), best),
            flush=True)
    if a.json:
        json.dump(results, open(a.json, "w"))


if __name__ == "__main__":
    main()

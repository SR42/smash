"""Memory and CPU of a process on Linux and macOS (MiB, seconds)."""
import ctypes, os, re, sys, threading, time
MAC = sys.platform == "darwin"
PRELOAD = "DYLD_INSERT_LIBRARIES" if MAC else "LD_PRELOAD"
if MAC:
    _l = ctypes.CDLL("/usr/lib/libproc.dylib")
    class _T(ctypes.Structure):
        _fields_ = [("numer", ctypes.c_uint32), ("denom", ctypes.c_uint32)]
    _t = _T(); ctypes.CDLL(None).mach_timebase_info(ctypes.byref(_t))

def _ru(pid):  # rusage_info_v2: uuid[16], user, system, wkups x2, pageins, wired, resident, footprint, ...
    b = (ctypes.c_uint64 * 40)()
    if _l.proc_pid_rusage(pid, 2, b):
        raise OSError("proc_pid_rusage")
    return b[2:]

def mem(pid):
    if MAC:
        return _ru(pid)[7] / 1048576
    return int(re.search(r"^Rss: +(\d+)", open(f"/proc/{pid}/smaps_rollup").read(), re.M)[1]) / 1024

def cpu(pid):
    if MAC:
        r = _ru(pid); return (r[0] + r[1]) * _t.numer / _t.denom / 1e9
    v = open(f"/proc/{pid}/stat").read().rsplit(")", 1)[1].split()
    return (int(v[11]) + int(v[12])) / os.sysconf("SC_CLK_TCK")

class Sampler(threading.Thread):
    """1 Hz memory samples per phase; CPU per phase."""
    def __init__(self, pid, phase):
        super().__init__(daemon=True)
        self.pid, self.x, self.c, self.on = pid, {}, {}, True
        self.phase = phase; self.c0 = cpu(pid); self.t0 = time.time(); self.start()
    def mark(self, phase):
        c, t = cpu(self.pid), time.time()
        self.c[self.phase] = (c - self.c0, t - self.t0)
        self.c0, self.t0, self.phase = c, t, phase
    def run(self):
        while self.on:
            try: self.x.setdefault(self.phase, []).append(mem(self.pid))
            except (OSError, TypeError): return
            time.sleep(1)
    def out(self):
        self.on = False; r = {"peak": max(max(v) for v in self.x.values())}
        for k, v in self.x.items():
            r[k + "_mem"] = sum(v) / len(v); r[k + "_late"] = sum(v[len(v) // 2:]) / len(v[len(v) // 2:])
        for k, (c, t) in self.c.items(): r[k + "_cpu"], r[k + "_s"] = c, t
        return r

def pct(x, p):
    x = sorted(x); return x[min(len(x) - 1, int(len(x) * p))]

def env_for(libs, extra, mfile=None):
    e = {k: v for k, v in os.environ.items() if not k.startswith("SMASH_") and k != PRELOAD}
    if libs: e[PRELOAD] = ":".join(libs)
    e.update(extra)
    if mfile: e["SMASH_METRICS_FILE"] = mfile
    return e

def metrics(f):
    try: s = open(f).read()
    except OSError: return {}
    m = {k: float(v) for k, v in re.findall(r"^(smash_\w+) ([\d.e+-]+)$", s, re.M)}
    return {k: v for k, v in m.items() if re.search(r"compressor_cpu|compressions_total|faults_total", k)}

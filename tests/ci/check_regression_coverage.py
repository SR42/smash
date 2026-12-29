#!/usr/bin/env python3
"""Gate: a fixed defect's regression test must really run in this CI job.

From upstream #168; the table is this branch's (its tests have other names
and other variants).

A test that the host cannot run exits 77 here and ctest lists it as skipped,
46 of them on an unprivileged x86-64 runner. Nobody reads that list in a
green job, so a regression test that starts to skip, or stops being
registered, goes unnoticed. This reads the JUnit file written by

    ctest --output-junit <file> --test-output-size-passed 1048576

and, for every row below that applies to this platform, fails unless the
tests exist (built and registered, at least the number named), ran, passed,
and printed no skip marker. A row for another platform is not checked.

    check_regression_coverage.py <junit.xml> [--table]
    check_regression_coverage.py --regex     # ctest -R for this platform's set

Add a row when a fix lands with its regression test. Only tests that run on
an unprivileged runner belong here (nothing that needs root, the idle bitmap
or the youngtrace module). Linux only: this branch's macOS build has not been
run, so no row names macOS and the gate passes there with nothing checked.
"""
import platform
import re
import sys
import xml.etree.ElementTree as ET

# (what it guards, test-name regex, platform, minimum number of matching tests)
# platform: "all", or a prefix of the platform key "<linux|macos>-<machine>"
# ("linux", "linux-aarch64"). The count is per platform: a variant that stops
# being registered (rustc missing, a renamed test) drops below it.
REQUIRED = [
    ("restore ordering, forced paths (upstream #167)", r"test_restore_order_.*", "linux", 14),
    ("restore against a third thread (upstream #156)", r"test_restore_race_.*", "linux", 6),
    ("fork inside a restore (upstream #165)", r"test_fork_restore_.*", "linux", 17),
    ("fork gate's slot table (upstream #205)", r"test_fork_gate_slots", "all", 1),
    ("fork child faulting before its atfork handler", r"test_fork_cold_stdio", "linux", 1),
    ("fork child's compressor (upstream #164)", r"test_fork_child_compressor_.*", "linux", 8),
    ("declined fault and the disposition (upstream #166)", r"test_fault_decline_.*", "linux", 4),
    ("an unowned fault between smash's handler and the application's (upstream #203)",
     r"test_signal_chain_(late.*|early_.*|raw_.*)", "linux", 6),
    ("SIGSYS on smash's threads (upstream #163)", r"test_seccomp_trap(_large_only)?", "linux", 2),
    ("calls a system call filter forbids (upstream #176)", r"test_seccomp_socket_.*", "linux", 6),
    ("smash's descriptors closed or taken by the program", r"test_fd_guard_.*", "linux", 16),
    # (not pidfd: it needs glibc 2.39 and skips below that)
    ("spawn and exec with arguments on cold pages",
     r"test_spawn_cold_(actions|attr|pid|busy|system|popen|exec)(_large_only)?", "linux", 14),
    ("the large-file names of wrapped functions (pread64, ...)", r"test_lfs_names.*", "linux", 2),
    ("Firefox's replace-malloc hook", r"test_moz_replace_.*", "linux", 3),
    ("two threads' first calls to two wrapped functions (upstream #179)", r"test_lazy_resolve_race", "linux", 1),
    ("smash-estimate: thread stacks counted in the projection (upstream #180)", r"test_smash_estimate_stack", "linux", 1),
    ("a thread's exit reads a cold DTV with every signal blocked (upstream #182)", r"test_thread_exit_tls.*", "linux", 3),
    ("a stdio call blocked on the program's memory (upstream #183/#185/#187)", r"test_stdio_blocked_read.*", "linux", 4),
    ("a socket ioctl whose argument points at compressed memory (after upstream #190)", r"test_ioctl_nested_.*", "linux", 8),
    ("a library's malloc wrapper around __libc_malloc taken for the system allocator (OpenFOAM)",
     r"test_malloc_wrapper(_tail)?(_large_only)?", "linux", 4),
    ("an allocator library behind smash without glibc's __libc_ names stays the system allocator",
     r"test_malloc_replacement(_large_only)?", "linux", 2),
    ("fault address with a tag (upstream #158)", r"test_tagged_fault(_large_only)?", "linux-aarch64", 2),
    ("fault signals never blocked", r"test_fault_signal_mask_.*", "linux", 7),
    ("page lock word and parking (upstream #153)", r"test_page_lock_(word|park)", "linux", 2),
    ("what counts as coming back (upstream #154)", r"test_thrash_classify(_large_only)?", "linux", 2),
    ("a page's own break-even window (upstream #194)", r"test_retention_breakeven(_large_only)?", "linux", 2),
    ("compressor exit hang (upstream #143)", r"test_compressor_shutdown_.*", "linux", 5),
    ("stop() during start()", r"test_start_stop_race", "linux", 1),
    ("shared output files (upstream #145)", r"test_log_sinks(_large_only)?", "linux", 2),
    ("futex waits (upstream #146, #148)", r"test_futex_wait.*", "linux", 5),
    ("futex waits, Rust condvar (needs rustc)", r"test_futex_rust.*", "linux", 2),
    ("wait pins against the compressor", r"test_compression_wait_pins.*", "linux", 3),
    ("pthread_getattr_np as a thread's first allocation", r"test_thread_getattr(_large_only)?", "linux", 2),
    ("JVM 'pthread_getattr_np failed with error = 14': malloc handed out a block on a compressed page and "
     "the kernel's first write was refused (upstream #201)", r"test_malloc_kernel_write(_protread|_uffd)?", "linux", 3),
    ("two adjacent faults from different call sites taken for a scan (upstream #217)", r"test_prefetch", "linux", 1),
    ("libsmash behind another malloc: strdup's block, fork(), dlerror() (upstream #214)",
     r"test_foreign_malloc_(strings|fork|dlerror)_te[01]", "linux", 6),
    ("a large block freed while watched came back inaccessible (upstream #218)",
     r"test_large_free_(watched|shadow|compressed).*", "linux", 13),
    ("RSS parts scan (upstream #144)", r"test_rss_parts_external", "linux", 1),
    ("memory-map calls through syscall() (upstream #200/#202)",
     r"test_(arena_app_calls_syscall(_large_only)?|raw_discard_(libc|go.*)|raw_mremap_libc_.*)", "linux", 10),
    ("tracked external mappings (upstream #141)", r"test_external_patterns(_large_only)?", "linux", 2),
    ("calls on arena memory", r"test_arena_app_calls(_large_only)?", "linux", 2),
    ("paths and out-parameters on compressed pages", r"test_path_efault.*|test_syscall_side_effect", "linux", 3),
    ("frame dropped while PROT_NONE was refused", r"test_vma_reclaim_cap", "linux", 1),
    ("direct block grown in place", r"test_realloc_direct", "linux", 1),
    ("where a thread cache keeps a stack, at every arena count", r"test_thread_cache_geometry_.*", "linux", 6),
    ("soak", r"test_soak.*", "linux", 4),
    ("fork under threads (upstream #132, #138)", r"test_fork_stress.*", "linux", 4),
]

# A test output line that means "this case did not exercise its subject".
SKIP_MARK = re.compile(r"\bSKIP\b|\bskipping\b|\(skipped\)")

# Skip lines that are expected on a platform, with the reason. Each entry:
# (platform-key regex, test-name regex, output-line regex, reason).
ALLOWED_SKIPS = [
]


def platform_key():
    osname = "macos" if sys.platform == "darwin" else "linux" if sys.platform.startswith("linux") else sys.platform
    mach = platform.machine().lower().replace("amd64", "x86_64").replace("arm64", "arm64")
    return osname, f"{osname}-{mach}"


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    osname, pkey = platform_key()
    if sys.argv[1] == "--regex":
        pats = sorted({pat for _, pat, plat, _ in REQUIRED if plat == "all" or pkey.startswith(plat)})
        print("^(" + "|".join(pats) + ")$")
        return 0
    if not any(plat == "all" or pkey.startswith(plat) for _, _, plat, _ in REQUIRED):
        print(f"no row applies to {pkey}: nothing checked.")
        return 0
    tree = ET.parse(sys.argv[1])
    cases = {}
    for tc in tree.getroot().iter("testcase"):
        out = tc.findtext("system-out") or ""
        status = tc.get("status", "")
        if tc.find("skipped") is not None:
            status = "skipped"
        if tc.find("failure") is not None or tc.find("error") is not None:
            status = "failed"
        cases[tc.get("name")] = (status, out)

    problems = []
    rows = []
    for issue, pat, plat, need in REQUIRED:
        if plat != "all" and not pkey.startswith(plat):
            continue
        rx = re.compile(r"(?:" + pat + r")$")
        names = sorted(n for n in cases if rx.match(n))
        if len(names) < need:
            problems.append(f"{issue}: only {len(names)} test(s) match {pat!r}, need >= {need} "
                            f"(not built or not registered on {pkey}?)")
        for n in names:
            status, out = cases[n]
            marks = [l.strip() for l in out.splitlines() if SKIP_MARK.search(l)]
            allowed = []
            for l in marks:
                for ap, at, al, why in ALLOWED_SKIPS:
                    if re.match(ap, pkey) and re.match(at + r"$", n) and re.search(al, l):
                        allowed.append((l, why))
                        break
            bad = [l for l in marks if l not in {a for a, _ in allowed}]
            if status != "run":
                verdict = {"skipped": "SKIPPED(77)", "failed": "FAILED"}.get(status, status.upper() or "?")
                problems.append(f"{issue}: {n} did not run and pass ({verdict})")
            elif bad:
                verdict = "SKIP-IN-OUTPUT"
                problems.append(f"{issue}: {n} exited 0 but skipped: {bad[0][:160]}")
            elif allowed:
                verdict = "ran (allowed skip: " + allowed[0][1] + ")"
            else:
                verdict = "ran"
            rows.append((issue, n, verdict))

    if "--table" in sys.argv or problems:
        w = max((len(r[1]) for r in rows), default=10)
        print(f"regression coverage on {pkey}:")
        for issue, n, v in rows:
            print(f"  {n:<{w}}  {v:<16}  {issue}")
    if problems:
        print(f"\n{len(problems)} regression test(s) not exercised on {pkey}:")
        for p in problems:
            print("  - " + p)
        return 1
    print(f"OK: {len(rows)} regression tests ran and passed on {pkey} with no skip.")
    return 0


if __name__ == "__main__":
    sys.exit(main())

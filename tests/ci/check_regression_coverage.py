#!/usr/bin/env python3
"""Gate: every bug's regression test must really RUN in this CI job.

ctest only prints a test's output when it fails, so a test that returns 0
after printing "SKIP: ..." (a platform guard, a capability probe, nothing got
compressed) looks exactly like a pass in the console log. This reads the
JUnit file written by

    ctest --output-junit <file> --test-output-size-passed 1048576

and, for every regression test that applies to this platform, fails unless
the test exists (was built and registered), ran (not 77 / disabled / not
run), passed, and printed no skip marker.  Tests on another platform's list
are not checked.

    check_regression_coverage.py <junit.xml> [--table]
    check_regression_coverage.py --regex     # ctest -R for this platform's set

Add a row to REQUIRED when a bug fix lands with its regression test.
"""
import platform
import re
import sys
import xml.etree.ElementTree as ET

# (issue(s), test-name regex, platforms, minimum number of matching tests)
# platforms: "linux", "macos" or "all". min counts are per platform: a variant
# that silently stops being registered (e.g. rustc missing) drops below it.
REQUIRED = [
    ("#155 PageMap OOB on tagged pointers", r"test_foreign_size(_large_only)?", "macos", 2),
    ("#158 arm64 TBI fault address", r"test_tagged_fault(_large_only)?", "macos", 2),
    ("#156 macOS restore lost writes", r"test_restore_race_.*", "macos", 6),
    ("#167 restore ordering / makeResidentPageWritable", r"test_restore_order_.*", "macos", 14),
    ("#167 restore ordering / makeResidentPageWritable", r"test_restore_order_.*", "linux", 22),
    ("#167 makeResidentPageWritable, soft-dirty off", r"test_restore_order_resident_nosoftdirty(_large_only)?",
     "linux", 2),
    ("#165 fork-child restore race", r"test_fork_restore_.*", "macos", 12),
    ("#165 fork-child restore race", r"test_fork_restore_.*", "linux", 22),
    ("#159/#169 uffd double-failure data loss / fallback zero-page race", r"test_uffd_restore_failsafe_.*",
     "linux", 4),
    ("#166 declined-fault handler reset", r"test_fault_decline_.*", "macos", 4),
    ("#166 declined-fault handler reset", r"test_fault_decline_.*", "linux", 8),
    ("#164 fork-child compressor", r"test_fork_child_compressor_.*", "macos", 4),
    ("#164 fork-child compressor", r"test_fork_child_compressor_.*", "linux", 8),
    ("#163 SIGSYS blocked", r"test_seccomp_trap(_large_only)?", "linux", 2),
    ("Firefox utility SIGSYS: no socket() after a sandbox", r"test_seccomp_socket_(fork|main)(_large_only)?", "linux", 4),
    ("Firefox content SIGSYS: /proc/self/mem before a sandbox", r"test_seccomp_socket_restore(_large_only)?", "linux", 2),
    ("Firefox lost messages: kernel writes into smash pages", r"test_kernel_write_.*", "macos", 15),
    ("Firefox lost IPC fds: recvmsg", r"test_kernel_write_recvmsg_(control|data_fd)(_large_only)?", "linux", 4),
    ("Syscall guard: kernel access to smash pages (argv, spawn, nested, ioctl, generated)",
     r"test_sysguard_.*", "linux", 8),
    ("Syscall guard: kernel access to smash pages (argv, spawn, nested, ioctl, generated)",
     r"test_sysguard_.*", "macos", 7),
    ("Syscall guard: device-specific variants (write$sndseq) applied to every fd pinned and restored "
     "ranges named by ordinary write() data (clangd)", r"test_sysguard_fdcond_.*", "linux", 6),
    ("Syscall guard: write-touch of a pinned PROT_READ page whose settle failed gave a page freed and "
     "decommitted in the window a hidden frame", r"test_guard_settle_retry_.*", "linux", 7),
    ("A freed large block with a PROT_READ page was cached and reused unwritable by the kernel",
     r"test_large_free_.*", "linux", 6),
    ("Syscall guard: quick scan of write() data agrees with a word-by-word loop", r"test_sysguard_scan", "all", 1),
    ("Smash behind another malloc: strdup & co. freed by the other allocator; fork() lock-order deadlock",
     r"test_foreign_malloc_(strings|fork)_te[01]", "linux", 4),
    ("Wrappers bypassed at newer glibc symbol versions (posix_spawn@2.15, openat@2.4, ...)",
     r"test_symbol_versions", "linux", 1),
    ("Lazily resolved wrappers: ENOSYS on concurrent first calls", r"test_lazy_resolve_race", "linux", 1),
    ("uffd mode turned on under app threads: MADV_FREE before uffdInit left registered pages MISSING (EFAULT)",
     r"test_uffd_publish_race_madvise(_large_only)?", "linux", 2),
    ("clangd RSS variance: syscall guard write-touched freed (EMPTY) pages, leaving them resident",
     r"test_guard_empty_touch(_large_only|_classic)?", "linux", 3),
    ("clangd / rust-analyzer SIGBUS: cached thread stacks' DTVs freed with every signal blocked",
     r"test_thread_exit_tls.*", "linux", 3),
    ("smash-estimate: unmanaged thread stacks counted in the projection", r"test_smash_estimate_stack", "linux", 1),
    ("JVM 'pthread_getattr_np failed with error = 14': malloc / realloc returned blocks on compressed "
     "pages, the kernel's first write got EFAULT", r"test_malloc_kernel_write(_nouffd)?", "linux", 2),
    ("malloc returned a block freed while its page was inaccessible (SMASH_AGE_ORDER != 3; default order "
     "in classic mode), the kernel's first write got EFAULT",
     r"test_malloc_kernel_write_coldfree_ageorder[0-9](_nouffd)?", "linux", 7),
    ("clangd EFAULT: stdio calls blocked in glibc's internal read() while their buffer goes cold",
     r"test_stdio_blocked_read.*", "linux", 6),
    ("stdio (fscanf, fprintf, fputs, setvbuf buffers) blocked in the kernel while the buffer goes cold",
     r"test_stdio_blocked_read(_large_only)?(_nouffd)?", "linux", 4),
    ("stdio probe found no stream allocation sites: blocked calls got EFAULT silently (fail-closed per-call pins)",
     r"test_stdio_blocked_read_(no_sites|probe_failed(_nouffd)?)", "linux", 3),
    ("stdio probe missed fopen's FILE site in ~half of starts (arena-memo entry made before the probe)",
     r"test_stdio_probe_sites", "linux", 1),
    ("#186 macOS stdio blocked in read$NOCANCEL / write$NOCANCEL while the buffer goes cold (EFAULT)",
     r"test_stdio_blocked_read_mac(_large_only)?", "macos", 2),
    ("#153 fork lock token", r"test_page_lock_fork", "all", 1),
    ("#154 thrash classify", r"test_thrash_classify(_large_only)?", "all", 2),
    ("SMASH_RETENTION=breakeven: per-page break-even thrash window", r"test_retention_breakeven(_large_only)?",
     "all", 2),
    ("#143 compressor exit hang", r"test_compressor_shutdown_.*", "all", 2),
    ("#145 log sinks", r"test_log_sinks(_large_only)?", "all", 2),
    ("#146/#148 futex waits", r"test_futex_wait(_large_only)?", "all", 2),
    ("#146/#148 futex waits", r"test_futex_raw.*", "linux", 4),
    ("#146/#148 futex waits", r"test_futex_internal.*", "linux", 4),
    ("#146/#148 futex waits (Rust condvar; needs rustc)", r"test_futex_rust.*", "linux", 2),
    ("#144 RSS_PARTS scan", r"test_rss_parts_external", "all", 1),
    ("#141 TE auto", r"test_te_auto.*", "macos", 2),
    ("#141 TE auto", r"test_te_auto.*", "linux", 4),
    ("Linux operator new did not record its caller: one arena for every C++ new, or the system allocator",
     r"test_operator_new_routing", "linux", 1),
    ("soak", r"test_soak(_large_only)?", "all", 2),
    ("#138/#132 fork stress", r"test_fork_stress(_large_only)?", "linux", 2),
    ("CompressStore first-fit free-list walk under recompression churn (45% of Unbound's CPU)",
     r"test_store_freelist", "all", 1),
    ("Unbound DNS p99: trim() held a CompressStore shard lock for its whole free-list walk",
     r"test_trim_handoff(_off|_oversub)?", "all", 3),
    ("Chunked trim: candidate pages, split-remainder headers, stale walk cursor (data corruption)",
     r"(test_trim_stress|test_store_freelist_single_hold)", "all", 2),
    ("Fault pairs from two call sites (Redis hash entry + key) taken for a sequential stream: useless prefetch",
     r"test_prefetch", "all", 1),
    ("SMASH_VERY_COLD_TICKS=9999 removed the zstd-1 fast tier too: nothing was compressed",
     r"test_very_cold_off_(full|large_only)", "all", 2),
    ("No-zeroing ablation builds never reclaimed a page with a freed slot", r"test_ablation_reclaim", "all", 1),
]

# A test output line that means "this case did not exercise its subject".
SKIP_MARK = re.compile(r"\bSKIP\b|\bskipping\b|\(skipped\)")

# Skip lines that are expected on a platform, with the reason. Each entry:
# (platform-key regex, test-name regex, output-line regex, reason).
# platform key: "<linux|macos>-<machine>", e.g. linux-aarch64, macos-arm64.
ALLOWED_SKIPS = [
    # fork_restore_race_test runs 4 restorers per scenario; "pin" exercises
    # the futex-wait pin interposers, which exist only on Linux. The other
    # three (none, prefetch, killswitch) must still PASS.
    (r"macos-", r"test_fork_restore_.*", r"\[\S+/pin\] SKIP: the futex-wait pin interposers are Linux-only",
     "pin restorer is Linux-only"),
    # arm64 Linux with soft-dirty on (the default) takes no tracking faults, so
    # the plain resident case cannot reach makeResidentPageWritable there; the
    # required test_restore_order_resident_nosoftdirty* variants cover it.
    (r"linux-aarch64", r"test_restore_order_resident(_large_only)?",
     r"SKIP: restore_order_test resident: no tracking faults on this platform",
     "no tracking faults with soft-dirty on (arm64); _nosoftdirty covers it"),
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
        pats = sorted({pat for _, pat, plat, _ in REQUIRED if plat in ("all", osname)})
        print("^(" + "|".join(pats) + ")$")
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
        if plat != "all" and plat != osname:
            continue
        rx = re.compile(pat + r"$")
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

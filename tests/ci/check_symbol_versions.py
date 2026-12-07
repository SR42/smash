#!/usr/bin/env python3
"""check_symbol_versions.py: every libc function libsmash interposes must be
exported at every symbol version libc defines for it.

usage: check_symbol_versions.py <libsmash.so> [<libc.so.6>]

A binary binds name@VERSION, the version it was linked against. If libsmash
exports name only at its base version, a binary linked against a newer
version binds straight to libc and smash's wrapper never runs: no error,
just silently uncovered (posix_spawn@GLIBC_2.15, execvpe@GLIBC_2.11 and
pthread_create@GLIBC_2.34 were all bypassed this way). Exit 1 if any
interposed name misses a version.

Known exceptions (KNOWN below) are versions smash deliberately does not
interpose, each with its reason.
"""
import re, subprocess, sys

# name@version -> why smash does not export it.
KNOWN = {
    # The pre-NPTL condvar ABI (struct pthread_cond_t of a different layout):
    # interposing it would misread the object. smash exports the GLIBC_2.3.2
    # (x86-64) / base (aarch64) versions.
    "pthread_cond_wait@GLIBC_2.2.5": "pre-NPTL compat ABI",
    "pthread_cond_timedwait@GLIBC_2.2.5": "pre-NPTL compat ABI",
    "pthread_cond_signal@GLIBC_2.2.5": "pre-NPTL compat ABI",
    "pthread_cond_broadcast@GLIBC_2.2.5": "pre-NPTL compat ABI",
    "pthread_cond_init@GLIBC_2.2.5": "pre-NPTL compat ABI",
    "pthread_cond_destroy@GLIBC_2.2.5": "pre-NPTL compat ABI",
}


def exports(path):
    out = subprocess.run(["objdump", "-T", path], capture_output=True, text=True, check=True).stdout
    syms = {}
    for line in out.splitlines():
        parts = line.split()
        if len(parts) < 6 or " DF " not in line or "*UND*" in line:
            continue
        name, ver = parts[-1], parts[-2].strip("()")
        if not ver.startswith("GLIBC_"):
            continue
        syms.setdefault(name, set()).add(ver)
    return syms


def libc_path():
    out = subprocess.run(["ldd", "/bin/sh"], capture_output=True, text=True).stdout
    m = re.search(r"libc\.so\.6 => (\S+)", out)
    return m.group(1) if m else "/lib64/libc.so.6"


def main():
    smash = exports(sys.argv[1])
    libc = exports(sys.argv[2] if len(sys.argv) > 2 else libc_path())
    missing = []
    for name, svers in sorted(smash.items()):
        if name not in libc:
            continue  # not a libc function (or not in this libc)
        for v in sorted(libc[name]):
            if v not in svers and f"{name}@{v}" not in KNOWN:
                missing.append(f"{name}@{v}")
    if missing:
        print(f"FAIL: libsmash interposes these names but not at these libc versions "
              f"(binaries linked against them bypass smash):")
        for m in missing:
            print(f"  {m}")
        return 1
    print(f"OK: {sum(1 for n in smash if n in libc)} interposed libc functions, every libc version exported")
    return 0


if __name__ == "__main__":
    sys.exit(main())

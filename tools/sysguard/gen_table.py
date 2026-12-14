#!/usr/bin/env python3
"""gen_table.py: turn syzdump's JSON IR into smash's syscall-guard table.

usage: gen_table.py <ir.json> <out.inc> --source "<provenance line>"

The output is a C++ fragment included by src/sysguard/table.h inside
namespace smash::sysguard::gen. It defines kTypes, kFields, kVariants,
kArgs, kKeys, kCalls and kByNr (see table.h for the layout).

Only what the guard needs survives:
- types reachable from a pointer argument; every pointer-free type becomes
  a blob (fixed size, or -1) or a NUL-terminated string;
- struct fields that hold a pointer, at a fixed offset (a field after a
  variable-length one has no fixed offset and is dropped; counted below);
- one entry per distinct (nr, keys, fd conditions, args).
A keyed variant with no pointer argument is kept: it says "this ioctl /
setsockopt takes no user memory", which differs from "unknown command".

fd conditions: a variant whose fd argument is a specific kind of object
(write$sndseq takes an fd_sndseq, an ALSA sequencer) applies only to fds
that can be one. Each fd resource kind gets an fstat signature from the
calls that create it (its constructors): a /dev path opened is a character
or block device, socket$X(AF_X, ...) a socket of family AF_X, pipe() a FIFO,
accept / dup inherit their input's; any other constructor (an anon inode
from ioctl, bpf, eventfd, ...) can be anything (no condition). The guard
checks a condition only when the variant would pin smash memory nothing
else pinned (sysguard.cpp, Walker::admit): one fstat, plus SO_DOMAIN for a
socket condition.
"""
import argparse, json, sys

KIND = {"blob": 0, "str": 1, "ptr": 2, "struct": 3, "array": 4, "union": 5}
SRC = {None: 0, "arg": 1, "argderef": 2, "field": 3}

# fd categories (table.h FdCat): the file type fstat reports.
CAT = {"reg": 1, "dir": 2, "chr": 4, "blk": 8, "fifo": 16, "sock": 32, "lnk": 64, "other": 128}
CAT_ALL = 255
CAT_DEV = CAT["chr"] | CAT["blk"]
ANY_DOMAIN = -1

# Calls whose path argument names the object created.
OPEN_CALLS = {"open", "openat", "openat2", "creat", "syz_open_dev"}
# Calls that return (as their result) an object of the same kind as their fd
# argument: an accepted socket has its listener's family, a dup is the same
# object. fcntl only for F_DUPFD / F_DUPFD_CLOEXEC.
INHERIT_CALLS = {"accept", "accept4", "dup", "dup2", "dup3"}
FCNTL_DUPFD = {0, 1030}
# Calls that create sockets; argument 0 is the address family.
SOCKET_CALLS = {"socket", "socketpair", "syz_init_net_socket"}
# Paths under /dev that are not device nodes: filesystems mounted there
# (POSIX shm, mqueue, hugetlbfs, binderfs's regular files), the fd links,
# sockets (syslog's /dev/log, Android's /dev/socket/).
DEV_NOT_DEVICE = ("/dev/shm/", "/dev/mqueue/", "/dev/hugepages/", "/dev/binderfs/", "/dev/fd/",
                  "/dev/stdin", "/dev/stdout", "/dev/stderr", "/dev/log", "/dev/socket/")


def is_device_path(v):
    v = v.rstrip("\x00")
    return (v.startswith("/dev/") and len(v) > len("/dev/") and ".." not in v
            and not any(v == p.rstrip("/") or v.startswith(p) for p in DEV_NOT_DEVICE))


def fd_signatures(d):
    """resource name -> (cats, domain): which fds can be of this kind.

    The union over the kind's precise constructors (calls creating exactly it
    or a sub-kind). Anything not understood is CAT_ALL: no condition.
    """
    calls = {c["name"]: c for c in d["calls"]}
    calls.update({c["name"]: c for c in d.get("pseudo") or []})
    res = d.get("resources") or {}
    memo = {}

    def key0(c):
        for k in c.get("keys") or []:
            if k["arg"] == 0:
                return k["val"]
        return None

    def ctor(name, stack):
        c = calls.get(name)
        if c is None:
            return None
        cn = c["call"]
        if cn in OPEN_CALLS:
            vals = [v for s in c.get("strs") or [] for v in s["vals"]]
            if vals and all(is_device_path(v) for v in vals):
                return (CAT_DEV, ANY_DOMAIN)
            return (CAT_ALL, ANY_DOMAIN)
        if cn in SOCKET_CALLS:
            dom = key0(c)
            return (CAT["sock"], ANY_DOMAIN if dom is None else dom)
        if cn in ("pipe", "pipe2"):
            return (CAT["fifo"], ANY_DOMAIN)
        if c.get("ret") and c.get("fds") and (cn in INHERIT_CALLS or (
                cn == "fcntl" and any(k["arg"] == 1 and k["val"] in FCNTL_DUPFD for k in c.get("keys") or []))):
            # An accepted socket has its listener's family; a dup is the
            # same object. A cycle (accept of the kind itself) adds nothing
            # the kind's other constructors do not.
            out = None
            for f in c["fds"][:1]:
                if f["res"] in stack:
                    continue
                out = union(out, sig(f["res"], stack))
            return out if out is not None else (0, ANY_DOMAIN)
        return None  # not understood

    def union(a, b):
        if a is None:
            return b
        cats = a[0] | b[0]
        if not a[0] & CAT["sock"]:
            dom = b[1]
        elif not b[0] & CAT["sock"]:
            dom = a[1]
        else:
            dom = a[1] if a[1] == b[1] else ANY_DOMAIN
        return (cats, dom)

    def sig(r, stack=frozenset()):
        if r in memo:
            return memo[r]
        ri = res.get(r)
        if ri is None or not ri["ctors"] or ri["kind"] == ["fd"]:
            out = (CAT_ALL, ANY_DOMAIN)
        else:
            # A kind declared on int32 rather than fd (sock_nl_generic_init)
            # is an fd only if every constructor is one this file knows to
            # return an fd; otherwise (a pid, a key serial) no condition.
            fdlike = ri["kind"][0] == "fd"
            out = None
            for name in ri["ctors"]:
                got = ctor(name, stack | {r})
                if got is None:
                    if not fdlike:
                        out = (CAT_ALL, ANY_DOMAIN)
                        break
                    got = (CAT_ALL, ANY_DOMAIN)
                out = union(out, got)
            if out is None or out[0] == 0:
                out = (CAT_ALL, ANY_DOMAIN)
            # syzkaller's socket kinds (sock_*, under "sock") are sockets.
            if fdlike and "sock" in ri["kind"][1:]:
                out = (CAT["sock"], out[1] if out[0] & CAT["sock"] else ANY_DOMAIN)
        if out[0] != CAT["sock"] and out[0] & CAT["sock"]:
            out = (out[0], ANY_DOMAIN)  # a mixed signature: no family check
        if not stack:
            memo[r] = out
        return out

    return sig


def conds_of(c, sig):
    """The fd conditions of call variant c: (arg, cats, domain) for every fd
    argument whose kind is narrower than "any fd"."""
    out = []
    for f in c.get("fds") or []:
        cats, dom = sig(f["res"])
        if cats != CAT_ALL:
            out.append((f["i"], cats, dom))
    return tuple(sorted(set(out)))


def cond_str(c):
    i, cats, dom = c
    names = [k for k, v in CAT.items() if cats & v]
    out = f"a{i} {'|'.join(names)}"
    if cats & CAT["sock"] and dom != ANY_DOMAIN:
        out += f" af={dom}"
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ir")
    ap.add_argument("out")
    ap.add_argument("--source", required=True)
    a = ap.parse_args()
    d = json.load(open(a.ir))
    T = d["types"]

    out_types, out_fields, out_variants = [], [], []
    memo = {}
    stats = {"dropped_varoff_fields": 0}

    def len_tuple(l):
        if not l:
            return (0, 0, 0, 0, 0)
        return (SRC[l["src"]], l.get("w", 0), l.get("i", 0), l.get("off", 0), l["unit"])

    # Types are interned by STRUCTURE, keeping only what the guard uses: where
    # pointers are, what they point to, and lengths. Pointer-free pointees are
    # all one blob (sizes dropped: a smash pointee without a length is pinned
    # to the end of its heap object, a superset), so syzkaller's variants that
    # differ only in payload types (1005 netlink sendmsg variants, 220
    # write$... variants) collapse into the few that place pointers
    # differently. Cyclic types keep one node per original type.
    interned = {}   # structural key -> node id
    nodes = []      # node id -> key
    memo = {}       # IR type -> node id
    placeholder = {}  # IR type on the current path -> placeholder node id
    resolve = {}    # placeholder id -> final id

    def intern(key):
        if key not in interned:
            interned[key] = len(nodes)
            nodes.append(key)
        return interned[key]

    def conv(t):
        if t in memo:
            return memo[t]
        if t in placeholder:  # a cycle back to a type being built
            return placeholder[t]
        ty = T[t]
        k = ty["k"]
        if k == "blob":
            nid = intern(("str",) if ty.get("str") else ("blob",))
            memo[t] = nid
            return nid
        placeholder[t] = intern(("ph", t))
        if k == "ptr":
            key = ("ptr", int(ty.get("opt", False)), conv(ty["elem"]))
        elif k == "array":
            key = ("array", ty["esize"], ty["count"], conv(ty["elem"]))
        elif k == "struct":
            fs = []
            for f in ty.get("fields", []):
                if f["off"] < 0:
                    stats["dropped_varoff_fields"] += 1
                    continue
                fs.append((f["off"], conv(f["t"]), len_tuple(f.get("len"))))
            key = ("struct", ty["size"], tuple(fs))
        elif k == "union":
            vs = tuple(sorted({conv(v) for v in ty.get("variants", [])}))
            key = ("union", ty["size"], vs)
        else:
            raise SystemExit(f"unknown kind {k}")
        ph = placeholder.pop(t)
        nid = vs[0] if k == "union" and len(vs) == 1 else intern(key)
        resolve[ph] = nid
        memo[t] = nid
        return nid

    def final(nid):
        while nid in resolve:
            nid = resolve[nid]
        return nid

    # Merging the variants that apply to the same call. The guard cannot tell
    # which device an fd is, so every variant of write() (49 of them carry
    # nested pointers: RDMA uverbs, SCSI generic, ...) applies to every
    # write(). Walking them one by one cost ~1 us per call. Merged, a call
    # reads each distinct pointer location once (write: 8 offsets).
    # merge() returns a node that pins a superset of what each input pins:
    # struct fields are united by offset (same offset: merged recursively),
    # pointees merged, a length kept only where all inputs agree, sizes
    # unknown (-1) where they differ.
    merge_memo = {}
    NOLEN = (0, 0, 0, 0, 0)

    def merge(ids, depth=0):
        ids = frozenset(final(i) for i in ids)
        flat = set()
        for i in ids:  # flatten unions
            if nodes[i][0] == "union":
                flat.update(final(v) for v in nodes[i][2])
            else:
                flat.add(i)
        ids = frozenset(flat)
        if len(ids) == 1:
            return next(iter(ids))
        if ids in merge_memo:
            return merge_memo[ids]
        if depth > 8:  # deep or cyclic: keep the alternatives as they are
            nid = intern(("union", -1, tuple(sorted(ids))))
            merge_memo[ids] = nid
            return nid
        by = {}
        for i in ids:
            by.setdefault(nodes[i][0], []).append(i)
        if set(by) <= {"blob", "str"}:
            nid = intern(("str",) if set(by) == {"str"} else ("blob",))
            merge_memo[ids] = nid
            return nid
        parts = []
        if "ptr" in by:
            ps = by["ptr"]
            parts.append(intern(("ptr", int(any(nodes[p][1] for p in ps)), merge([nodes[p][2] for p in ps], depth + 1))))
        if "struct" in by:
            ss = by["struct"]
            sizes = {nodes[s][1] for s in ss}
            fields = {}
            for s in ss:
                for off, c, l in nodes[s][2]:
                    fields.setdefault(off, []).append((c, l))
            fs = []
            for off in sorted(fields):
                cs = fields[off]
                lens = {l for _, l in cs}
                fs.append((off, merge([c for c, _ in cs], depth + 1), lens.pop() if len(lens) == 1 else NOLEN))
            parts.append(intern(("struct", sizes.pop() if len(sizes) == 1 and "blob" not in by and "str" not in by else -1, tuple(fs))))
        if "array" in by:
            groups = {}
            for a in by["array"]:
                groups.setdefault((nodes[a][1], nodes[a][2]), []).append(nodes[a][3])
            for (esize, count), elems in sorted(groups.items()):
                parts.append(intern(("array", esize, count, merge(elems, depth + 1))))
        nid = parts[0] if len(parts) == 1 else intern(("union", -1, tuple(sorted(set(parts)))))
        merge_memo[ids] = nid
        return nid

    def emit_types(used_roots):
        # Number the reachable nodes, then emit them.
        order, index = [], {}

        def visit(nid):
            nid = final(nid)
            if nid in index:
                return index[nid]
            index[nid] = len(order)
            order.append(nid)
            key = nodes[nid]
            if key[0] == "ptr":
                visit(key[2])
            elif key[0] == "array":
                visit(key[3])
            elif key[0] == "struct":
                for _, c, _ in key[2]:
                    visit(c)
            elif key[0] == "union":
                for c in key[2]:
                    visit(c)
            return index[nid]

        for r in used_roots:
            visit(r)
        for nid in order:
            key = nodes[nid]
            ix = lambda c: index[final(c)]
            if key[0] in ("blob", "str"):
                out_types.append([KIND[key[0]], 0, 0, -1, 0, 0, -1, key[0]])
            elif key[0] == "ptr":
                out_types.append([KIND["ptr"], key[1], 0, 8, ix(key[2]), 0, -1, "ptr"])
            elif key[0] == "array":
                out_types.append([KIND["array"], 0, 0, -1, ix(key[3]), key[1], key[2], "array"])
            elif key[0] == "struct":
                first = len(out_fields)
                out_fields.extend((off, ix(c), l) for off, c, l in key[2])
                out_types.append([KIND["struct"], 0, len(key[2]), key[1], first, 0, -1, "struct"])
            elif key[0] == "union":
                first = len(out_variants)
                out_variants.extend(ix(c) for c in key[2])
                out_types.append([KIND["union"], 0, len(key[2]), key[1], first, 0, -1, "union"])
            else:
                raise SystemExit(f"unresolved node {key}")
        return lambda nid: index[final(nid)]

    # syzkaller's "$auto" variants are machine-extracted (syz-declextract) and
    # sometimes wrong in ways that matter here: pwrite64$auto describes the
    # data buffer as a NUL-terminated string, and the guard would read past the
    # real buffer looking for the NUL. Use them only for calls that have no
    # hand-written description.
    described = {c["call"] for c in d["calls"] if not c["name"].endswith("$auto")}
    fdsig = fd_signatures(d)
    seen = set()
    calls = []
    dropped_auto = 0
    for c in d["calls"]:
        if c["name"].endswith("$auto") and c["call"] in described:
            dropped_auto += 1
            continue
        keys = tuple(sorted((k["arg"], k["w"], k["val"]) for k in c.get("keys") or []))
        args = tuple((x["i"], conv(x["t"]), len_tuple(x.get("len"))) for x in c["args"])
        if not args and not keys:
            continue
        args = tuple((i, final(t), l) for i, t, l in args)
        conds = conds_of(c, fdsig)
        sig = (c["nr"], keys, conds, args)
        if sig in seen:
            continue
        seen.add(sig)
        calls.append((c["nr"], keys, conds, args, c["name"]))

    # A condition every variant of a number shares is the syscall's own
    # (sendmsg, setsockopt: every variant takes a socket; for any other fd
    # the kernel fails before it reads user memory). Dropping a condition
    # only ever widens what is pinned; it saves the fd check on every call.
    by_nr_conds = {}
    for nr, keys, conds, args, name in calls:
        by_nr_conds.setdefault(nr, []).append(conds)
    implied = {}
    for nr, cl in by_nr_conds.items():
        on = None
        for conds in cl:
            got = {}
            for i, cats, dom in conds:
                got[i] = got.get(i, 0) | cats
            on = got if on is None else {i: on[i] | got[i] for i in on if i in got}
        implied[nr] = {(i, cats, ANY_DOMAIN) for i, cats in (on or {}).items()}
    calls = [(nr, keys, tuple(c for c in conds if c not in implied[nr]), args, name)
             for nr, keys, conds, args, name in calls]

    # One entry per (nr, keys, conds): all the variants that apply to the
    # same call (same number, same key values) and the same kinds of fd,
    # merged argument by argument. Variants of different fd kinds are not
    # merged: the guard applies each only to fds that can be that kind.
    groups = {}
    for nr, keys, conds, args, name in calls:
        groups.setdefault((nr, keys, conds), []).append((args, name))
    merged = []
    for (nr, keys, conds), vs in groups.items():
        per_arg = {}
        for args, _ in vs:
            for i, t, l in args:
                per_arg.setdefault(i, []).append((t, l))
        margs = []
        for i in sorted(per_arg):
            ts = per_arg[i]
            lens = {l for _, l in ts}
            margs.append((i, merge([t for t, _ in ts]), lens.pop() if len(lens) == 1 else NOLEN))
        name = vs[0][1] if len(vs) == 1 else f"{vs[0][1].split('$')[0]} ({len(vs)} variants merged)"
        if conds:
            name += " if " + ", ".join(cond_str(c) for c in conds)
        merged.append((nr, keys, conds, tuple(margs), name))
    stats["merged_from"] = len(calls)
    calls = merged

    # A conditional entry keeps only what the unconditional entries of the
    # same call do not already walk and pin the same way: the guard walks
    # those first, so re-walking the shared parts (recvmsg's msghdr and
    # iovecs, for each socket family's variant) only costs. A part is shared
    # when it is the same pointer (same argument, or same field offset in the
    # same object), with the same length source and, without one, the same
    # pointee size, and the same type below. Dropping it leaves the set of
    # pinned pages as it was.
    def psize(nid):
        k = nodes[final(nid)]
        return k[1] if k[0] in ("struct", "union") else -1

    def dptr(e, u, same_len):
        """What pointer e adds over pointer u (None: nothing)."""
        e, u = final(e), final(u)
        if e == u and same_len:
            return None
        ke, ku = nodes[e], nodes[u]
        if ke[0] != "ptr" or ku[0] != "ptr" or not same_len:
            return e
        pe, pu = final(ke[2]), final(ku[2])
        if nodes[pe][0] == "str" or nodes[pu][0] == "str":
            return None if pe == pu else e
        if psize(pe) != psize(pu):  # a different extent when no length is given
            return e
        d = dobj(pe, pu)
        return None if d is None else intern(("ptr", ke[1], d))

    def dobj(e, u):
        """What walking object type e adds over walking u at the same address."""
        e, u = final(e), final(u)
        if e == u:
            return None
        ke, ku = nodes[e], nodes[u]
        if ke[0] == "blob":
            return None  # nothing inside to walk
        if ke[0] == "ptr" and ku[0] == "ptr":
            return dptr(e, u, True)
        if ke[0] == "struct" and ku[0] == "struct":
            uf = {off: (t, l) for off, t, l in ku[2]}
            fs = []
            for off, t, l in ke[2]:
                if off in uf and uf[off][1] == l:
                    ut = uf[off][0]
                    d = dptr(t, ut, True) if nodes[final(t)][0] == "ptr" else dobj(t, ut)
                    if d is None:
                        continue
                    fs.append((off, d, l))
                else:
                    fs.append((off, t, l))
            if not fs:
                return None
            return intern(("struct", ke[1], tuple(fs)))
        if ke[0] == "array" and ku[0] == "array" and ke[1:3] == ku[1:3]:
            d = dobj(ke[3], ku[3])
            return None if d is None else intern(("array", ke[1], ke[2], d))
        return e

    pruned = 0
    uncond = {}
    for nr, keys, conds, args, name in calls:
        if not conds:
            uncond.setdefault((nr, keys), []).append(args)
    out = []
    for nr, keys, conds, args, name in calls:
        if conds:
            us = uncond.get((nr, keys), []) + (uncond.get((nr, ()), []) if keys else [])
            nargs = []
            for i, t, l in args:
                keep = t
                for uargs in us:
                    for ui, ut, ul in uargs:
                        if ui == i and keep is not None:
                            # Same length source; without one, dptr compares
                            # the pointee sizes.
                            keep = dptr(keep, ut, ul == l)
                if keep is None:
                    pruned += 1
                    continue
                nargs.append((i, keep, l))
            args = tuple(nargs)
            if not args and not keys:
                continue  # nothing beyond the unconditional entries (a keyed one still counts as a match)
        out.append((nr, keys, conds, args, name))
    calls = out
    stats["pruned_args"] = pruned
    # Unconditional entries first within a number: the guard walks them
    # before any conditional one, so a conditional walk can tell which pages
    # are already pinned (and need no fd check).
    calls.sort(key=lambda x: (x[0], len(x[2]) != 0, len(x[1]) == 0, x[1], x[2]))
    ix = emit_types([t for c in calls for _, t, _ in c[3]])
    calls = [(nr, keys, conds, tuple((i, ix(t), l) for i, t, l in args), name)
             for nr, keys, conds, args, name in calls]

    out_args, out_keys, out_conds, out_calls = [], [], [], []
    for nr, keys, conds, args, name in calls:
        out_calls.append((nr, len(out_keys), len(keys), len(out_args), len(args), len(out_conds), len(conds), name))
        out_keys.extend(keys)
        out_args.extend(args)
        out_conds.extend(conds)

    # Every syscall the descriptions know is "known": one with no entries
    # takes no user memory (mprotect, close, ...) and the guard does nothing.
    # An unknown number (first == UNKNOWN) gets the fallback.
    known = {c["nr"] for c in d["calls"]}
    max_nr = max(known) if known else 0
    UNKNOWN = 0xFFFFFFFF
    by_nr = [[UNKNOWN if nr not in known else 0, 0] for nr in range(max_nr + 1)]
    for i, c in enumerate(out_calls):
        e = by_nr[c[0]]
        if e[1] == 0:
            e[0] = i  # the calls of one nr are contiguous (sorted by nr)
        e[1] += 1

    def lstr(l):
        return "{%d, %d, %d, %d, %d}" % l

    with open(a.out, "w") as f:
        w = f.write
        w("// GENERATED by tools/sysguard/gen_table.py -- do not edit.\n")
        w(f"// {a.source}\n")
        w("// Derived from syzkaller's syscall descriptions (Apache License 2.0,\n")
        w("// https://github.com/google/syzkaller).\n")
        w(f"// os={d['os']} arch={d['arch']} types={len(out_types)} fields={len(out_fields)} "
          f"variants={len(out_calls)} args={len(out_args)} keys={len(out_keys)} conds={len(out_conds)} "
          f"dropped_varoff_fields={stats['dropped_varoff_fields']} dropped_auto={dropped_auto} "
          f"pruned_args={stats['pruned_args']}\n")
        w(f"inline constexpr uint32_t kPtrSize = {d['ptrsize']};\n")
        w("inline constexpr Type kTypes[] = {\n")
        for t in out_types:
            w("    {%d, %d, %d, %d, %d, %d, %d},  // %s\n" % (t[0], t[1], t[2], t[3], t[4], t[5], t[6], t[7][:60]))
        w("};\n")
        w("inline constexpr Field kFields[] = {\n")
        for off, t, l in out_fields or [(0, 0, (0, 0, 0, 0, 0))]:
            w("    {%d, %d, %s},\n" % (off, t, lstr(l)))
        w("};\n")
        w("inline constexpr uint32_t kVariants[] = {\n    ")
        w(", ".join(str(v) for v in (out_variants or [0])))
        w("\n};\n")
        w("inline constexpr Arg kArgs[] = {\n")
        for i, t, l in out_args or [(0, 0, (0, 0, 0, 0, 0))]:
            w("    {%d, %d, %s},\n" % (i, t, lstr(l)))
        w("};\n")
        w("inline constexpr Key kKeys[] = {\n")
        for arg, kw, val in out_keys or [(0, 0, 0)]:
            w("    {%d, %d, 0x%xull},\n" % (arg, kw, val))
        w("};\n")
        w("inline constexpr Cond kConds[] = {\n")
        for arg, cats, dom in out_conds or [(0, 0, -1)]:
            w("    {%d, 0x%02x, %d},\n" % (arg, cats, dom))
        w("};\n")
        w("inline constexpr Call kCalls[] = {\n")
        for nr, k0, nk, a0, na, c0, nc, name in out_calls:
            w("    {%d, %d, %d, %d, %d, %d, %d},  // %s\n" % (nr, k0, nk, a0, na, c0, nc, name))
        w("};\n")
        w("inline constexpr NrRange kByNr[] = {\n")
        for i, (first, n) in enumerate(by_nr):
            w("    {%du, %d},%s\n" % (first, n, f"  // {i}" if i % 16 == 0 else ""))
        w("};\n")
    print(f"{a.out}: types={len(out_types)} fields={len(out_fields)} variants={len(out_calls)} "
          f"args={len(out_args)} keys={len(out_keys)} conds={len(out_conds)} max_nr={max_nr} "
          f"dropped_varoff_fields={stats['dropped_varoff_fields']} dropped_auto={dropped_auto}", file=sys.stderr)


if __name__ == "__main__":
    main()

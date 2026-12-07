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
- one entry per distinct (nr, keys, args): syzkaller's variants that differ
  only in resource types (which fd) collapse.
A keyed variant with no pointer argument is kept: it says "this ioctl /
setsockopt takes no user memory", which differs from "unknown command".
"""
import argparse, json, sys

KIND = {"blob": 0, "str": 1, "ptr": 2, "struct": 3, "array": 4, "union": 5}
SRC = {None: 0, "arg": 1, "argderef": 2, "field": 3}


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
        sig = (c["nr"], keys, args)
        if sig in seen:
            continue
        seen.add(sig)
        calls.append((c["nr"], keys, args, c["name"]))

    # One entry per (nr, keys): all the variants that apply to the same
    # call (same number, same key values) merged argument by argument.
    groups = {}
    for nr, keys, args, name in calls:
        groups.setdefault((nr, keys), []).append((args, name))
    merged = []
    for (nr, keys), vs in groups.items():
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
        merged.append((nr, keys, tuple(margs), name))
    stats["merged_from"] = len(calls)
    calls = merged
    calls.sort(key=lambda x: (x[0], len(x[1]) == 0, x[1]))
    ix = emit_types([t for c in calls for _, t, _ in c[2]])
    calls = [(nr, keys, tuple((i, ix(t), l) for i, t, l in args), name) for nr, keys, args, name in calls]

    out_args, out_keys, out_calls = [], [], []
    for nr, keys, args, name in calls:
        out_calls.append((nr, len(out_keys), len(keys), len(out_args), len(args), name))
        out_keys.extend(keys)
        out_args.extend(args)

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
          f"variants={len(out_calls)} args={len(out_args)} keys={len(out_keys)} "
          f"dropped_varoff_fields={stats['dropped_varoff_fields']} dropped_auto={dropped_auto}\n")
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
        w("inline constexpr Call kCalls[] = {\n")
        for nr, k0, nk, a0, na, name in out_calls:
            w("    {%d, %d, %d, %d, %d},  // %s\n" % (nr, k0, nk, a0, na, name))
        w("};\n")
        w("inline constexpr NrRange kByNr[] = {\n")
        for i, (first, n) in enumerate(by_nr):
            w("    {%du, %d},%s\n" % (first, n, f"  // {i}" if i % 16 == 0 else ""))
        w("};\n")
    print(f"{a.out}: types={len(out_types)} fields={len(out_fields)} variants={len(out_calls)} "
          f"args={len(out_args)} keys={len(out_keys)} max_nr={max_nr} "
          f"dropped_varoff_fields={stats['dropped_varoff_fields']} dropped_auto={dropped_auto}", file=sys.stderr)


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""gen_darwin.py: generate the macOS syscall-guard table and wrapper list.

usage: gen_darwin.py <ast.json> <libsystem_kernel.tbd> <darwin_overrides.txt> <out_table.inc> <out_fns.inc>

The descriptions come from the SDK itself: clang's AST dump of
tools/sysguard/darwin_protos.c gives every exported function's exact
prototype and every struct's fields. The generator derives, per function:
  - which arguments are pointers and what they point to: a string
    (const char*), a buffer (void*, char*), a struct (struct X*), an array
    of structs counted by the next argument (struct kevent64_s*, int n), an
    argv-style string array (char* const*);
  - nested pointers inside those structs, from the struct's own fields
    (msghdr.msg_iov -> struct iovec[msg_iovlen] -> iov_base[iov_len]),
    with lengths from sibling fields named like the pointer
    (iov_base/iov_len, msg_name/msg_namelen, aio_buf/aio_nbytes).
Sizes and offsets are emitted as sizeof / offsetof expressions compiled
against the same SDK headers, so layouts are right by construction.
A length the heuristics miss only widens the pin: a smash pointee without
a length is pinned to the end of its heap object. darwin_overrides.txt
excludes functions and fields and corrects descriptions.

<out_table.inc>: the tables (as src/sysguard/table.h describes), indexed by
function id. <out_fns.inc>: SG_DARWIN_FN(name, id) for every function the
generated wrappers interpose.
"""
import fnmatch, json, re, sys

NOLEN = ("0", "0", 0, "0", "0")


def strip(t):
    t = re.sub(r"\b(restrict|__restrict|_Nonnull|_Nullable|__unsafe_unretained)\b", "", t)
    return re.sub(r"\s+", " ", t).strip()


def main():
    if sys.argv[1] == "--build":
        # At build time (CMakeLists.txt): against the SDK being compiled with,
        # so the table only names what that SDK declares.
        #   gen_darwin.py --build <clang> <sdk> <darwin_protos.c> <overrides> <out_table> <out_fns>
        import subprocess
        clang, sdk, protos, ov_path, out_table, out_fns = sys.argv[2:8]
        r = subprocess.run([clang, "-Xclang", "-ast-dump=json", "-fsyntax-only", "-isysroot", sdk, protos],
                           capture_output=True, text=True)
        if r.returncode != 0:
            raise SystemExit(f"clang AST dump failed:\n{r.stderr[-2000:]}")
        ast = json.loads(r.stdout)
        tbd_path = f"{sdk}/usr/lib/system/libsystem_kernel.tbd"
    else:
        ast_path, tbd_path, ov_path, out_table, out_fns = sys.argv[1:6]
        ast = json.load(open(ast_path))

    # ── overrides ──
    exclude, skip_fields, forced, handwrapped = set(), set(), {}, set()
    for line in open(ov_path):
        line = line.split("#", 1)[0].strip()
        if not line:
            continue
        kind, _, rest = line.partition(" ")
        rest = rest.strip()
        if kind == "handwrapped":  # described here, interposed by a hand-written wrapper
            handwrapped.update(rest.split())
        elif kind == "exclude":
            exclude.update(rest.split())
        elif kind == "opaque":  # struct.field never dereferenced by the kernel
            skip_fields.update(rest.split())
        elif kind == "arg":     # arg fn i spec
            fn, i, spec = rest.split(None, 2)
            forced[(fn, int(i))] = spec
        else:
            raise SystemExit(f"bad override line: {line}")

    # ── exports ──
    text = open(tbd_path).read()
    names = set()
    for m in re.finditer(r"- targets:\s*\[([^\]]*)\]\s*symbols:\s*\[([^\]]*)\]", text):
        if "arm64-macos" in m.group(1):
            names.update(s[1:] for s in re.findall(r"'?(_[_$A-Za-z0-9.]+)'?", m.group(2))
                         if not s.startswith("__"))

    # ── AST: functions and records ──
    funcs, records, typedefs = {}, {}, {}

    def visit(n, parent_rec=None):
        k = n.get("kind")
        if k == "FunctionDecl" and n.get("name") in names and n["name"] not in funcs:
            ps = [(c.get("name", ""), strip(c["type"].get("qualType", "")), strip(c["type"].get("desugaredQualType", c["type"].get("qualType", ""))))
                  for c in n.get("inner", []) if c.get("kind") == "ParmVarDecl"]
            ft = n["type"]["qualType"]
            funcs[n["name"]] = {"ret": strip(ft.split("(")[0]), "params": ps, "variadic": "..." in ft}
        if k == "RecordDecl" and n.get("completeDefinition") and n.get("name"):
            records.setdefault(f"{n['tagUsed']} {n['name']}", n)
        if k == "TypedefDecl":
            typedefs[n["name"]] = strip(n["type"].get("desugaredQualType", n["type"].get("qualType", "")))
        for c in n.get("inner", []) or []:
            visit(c)

    visit(ast)

    # ── type model ──
    nodes, interned = [], {}

    def intern(key):
        if key not in interned:
            interned[key] = len(nodes)
            nodes.append(key)
        return interned[key]

    BLOB, STR = intern(("blob",)), intern(("str",))

    def canon(t):  # follow typedefs to the underlying type spelling
        seen = 0
        while t in typedefs and seen < 10:
            t = typedefs[t]
            seen += 1
        return t

    def pointee(t):
        t = strip(t)
        if not t.endswith("*") or "(" in t:
            return None
        return strip(re.sub(r"\b(const|volatile)\b", "", t[:-1]))

    INTS = re.compile(r"^(unsigned |signed )?(char|short|int|long|long long|size_t|ssize_t|socklen_t|u?int\d+_t|nfds_t|off_t|pid_t|uid_t|gid_t|user_size_t|user_ssize_t|__darwin_\w+)$")

    def is_int(t):
        return bool(INTS.match(canon(strip(t)))) or canon(strip(t)) in ("unsigned long", "unsigned int", "long", "int")

    rec_memo, building = {}, set()

    def members(rec):  # (expr name, qualType, desugared) incl. anonymous-union members
        out = []
        inner = rec.get("inner", [])
        for c in inner:
            if c.get("kind") == "FieldDecl" and c.get("name"):
                out.append((c["name"], strip(c["type"].get("qualType", "")),
                            strip(c["type"].get("desugaredQualType", c["type"].get("qualType", "")))))
            elif c.get("kind") == "RecordDecl" and not c.get("name") and c.get("completeDefinition"):
                out.extend(members(c))  # anonymous struct/union: its members are the parent's
        return out

    def size_field(fields, i, fname):
        # a sibling length for pointer field fname: prefix + len/size/nbytes/count
        pre = fname.split("_")[0] + "_" if "_" in fname else fname
        cands = [f for f in fields if f[0] != fname and is_int(f[2]) and
                 (f[0].startswith(pre) or f[0].startswith(fname)) and
                 re.search(r"(len|size|nbytes|count|cnt)$", f[0])]
        if not cands:
            return None

        # the one sharing the longest prefix with the pointer's name
        # (aio_iov -> aio_iovcnt, not aio_nbytes; sae_dstaddr -> sae_dstaddrlen)
        def common(a, b):
            n = 0
            while n < min(len(a), len(b)) and a[n] == b[n]:
                n += 1
            return n

        return max(cands, key=lambda f: common(f[0], fname))[0]

    def record(rtype, depth=0):
        rtype = canon(rtype)
        if rtype in rec_memo:
            return rec_memo[rtype]
        rec = records.get(rtype)
        if rec is None or depth > 4 or rtype in building:
            return None
        building.add(rtype)
        fields = members(rec)
        fs = []
        for i, (fname, q, d) in enumerate(fields):
            if f"{rtype.split()[-1]}.{fname}" in skip_fields:
                continue
            pt = pointee(d)
            if pt is not None:
                lf = size_field(fields, i, fname)
                t, unit = pointer_to(pt, depth + 1)
                if t is None:
                    continue
                ln = NOLEN
                if lf:
                    ln = ("3", f"sizeof((({rtype}*)0)->{lf})", 0, f"offsetof({rtype}, {lf})", unit)
                    if nodes[t][0] == "struct":  # a count of structs
                        t = intern(("array", f"sizeof({canon(pt)})", -1, t))
                fs.append((f"offsetof({rtype}, {fname})", intern(("ptr", t)), ln))
            elif canon(d).startswith(("struct ", "union ")) and "[" not in d:
                sub = record(canon(d), depth + 1)
                if sub is not None:
                    fs.append((f"offsetof({rtype}, {fname})", sub, NOLEN))
        building.discard(rtype)
        nid = intern(("struct", f"sizeof({rtype})", tuple(fs))) if fs else None
        rec_memo[rtype] = nid
        return nid

    def pointer_to(pt, depth=0):
        """(node, unit) for a pointee type spelling; node None: not worth describing (function pointer)."""
        c = canon(pt)
        if c in ("void", "char", "unsigned char", "signed char", "uint8_t", "int8_t"):
            return BLOB, "1"
        if c.startswith(("struct ", "union ")):
            r = record(c, depth)
            return (r if r is not None else BLOB), f"sizeof({c})"
        if c.endswith("*"):  # a pointer to pointers: argv-style strings, or struct pointers (aio_suspend)
            inner = pointee(c)
            ic = canon(inner) if inner is not None else ""
            if ic == "char":
                return intern(("array", "sizeof(char*)", -1, intern(("ptr", STR)))), "sizeof(char*)"
            if ic.startswith(("struct ", "union ")):
                r = record(ic, depth)
                return intern(("array", "sizeof(void*)", -1, intern(("ptr", r if r is not None else BLOB)))), "sizeof(void*)"
            return BLOB, "sizeof(void*)"
        return BLOB, f"sizeof({c})"

    # How the parameter after a pointer relates to it. The SDK headers leave
    # most parameter names out, so only these count:
    #   bytes: typed size_t / socklen_t / user_size_t   (read, bind, getxattr)
    #   count: named n*, count, cnt, num*, or typed nfds_t (kevent64's
    #          nchanges / nevents, poll, aio_suspend's nent)
    # An unnamed int (recvmsg's flags, readv's iovcnt) is neither; readv and
    # friends get their count from darwin_overrides.txt.
    def relation(ps, j):
        if j >= len(ps):
            return None
        name, q, d = ps[j]
        if pointee(d) is not None or not is_int(d):
            return None
        if q in ("size_t", "socklen_t", "user_size_t", "__darwin_size_t", "__darwin_socklen_t"):
            return "bytes"
        if q == "nfds_t" or re.fullmatch(r"(n[a-z_]*|count|cnt|num[a-z_]*)", name or ""):
            return "count"
        return None

    def arg_desc(fn, ps, i):
        name, q, d = ps[i]
        spec = forced.get((fn, i))
        if spec == "none":
            return None
        pt = pointee(d)
        if pt is None:
            return None
        c = canon(pt)
        rel = relation(ps, i + 1)
        j = i + 1
        if spec and spec.startswith(("len=", "count=")):
            rel, j = spec.split("=")[0].replace("len", "bytes"), int(spec.split("=")[1])
        if spec == "str" or (spec is None and c == "char" and "const" in q and rel != "bytes"):
            return (intern(("ptr", STR)), NOLEN)
        t, unit = pointer_to(pt)
        if t is None:
            return None
        if rel is None:
            return (intern(("ptr", t)), NOLEN)
        w = f"sizeof({canon(ps[j][2])})"
        if rel == "bytes":
            return (intern(("ptr", t)), ("1", w, j, "0", "1"))
        if nodes[t][0] != "array":
            t = intern(("array", unit, -1, t))
        return (intern(("ptr", t)), ("1", w, j, "0", unit))

    # ── functions ──
    fn_list = []
    stats = {"no_ptr": 0, "excluded": 0, "mig": 0}
    for fn in sorted(funcs):
        f = funcs[fn]
        if "$" in fn or any(fnmatch.fnmatchcase(fn, pat) for pat in exclude):
            stats["excluded"] += 1
            continue
        if f["ret"] in ("kern_return_t", "mach_msg_return_t") and not any(k[0] == fn for k in forced):
            stats["mig"] += 1  # MIG stubs: the reply is copied out in user mode
            continue
        if f["variadic"] and fn not in handwrapped:
            stats["excluded"] += 1  # variadic ones are hand-written wrappers
            continue
        ps = f["params"]
        if len(ps) > 8:
            continue
        args = []
        for i in range(len(ps)):
            a = arg_desc(fn, ps, i)
            if a:
                args.append((i,) + a)
        if not args:
            stats["no_ptr"] += 1
            continue
        fn_list.append((fn, tuple(args)))

    # ── emit ──
    order, index = [], {}

    def visit_node(n):
        if n in index:
            return
        index[n] = len(order)
        order.append(n)
        k = nodes[n]
        if k[0] == "ptr":
            visit_node(k[1])
        elif k[0] == "array":
            visit_node(k[3])
        elif k[0] == "struct":
            for _, c, _ in k[2]:
                visit_node(c)

    for _, args in fn_list:
        for _, t, _ in args:
            visit_node(t)

    L = []
    w = L.append
    w("// GENERATED by tools/sysguard/gen_darwin.py from the macOS SDK -- do not edit.")
    w(f"// {len(fn_list)} functions; {len(order)} types. Offsets and sizes are offsetof /")
    w("// sizeof against the SDK headers (included by sysguard.cpp before this file).")
    w("inline constexpr uint32_t kPtrSize = sizeof(void*);")
    types, fields = [], []
    for n in order:
        k = nodes[n]
        if k[0] == "blob":
            types.append("{kBlob, 0, 0, -1, 0, 0, -1}")
        elif k[0] == "str":
            types.append("{kStr, 0, 0, -1, 0, 0, -1}")
        elif k[0] == "ptr":
            types.append(f"{{kPtr, 1, 0, 8, {index[k[1]]}, 0, -1}}")
        elif k[0] == "array":
            types.append(f"{{kArray, 0, 0, -1, {index[k[3]]}, static_cast<int32_t>({k[1]}), {k[2]}}}")
        elif k[0] == "struct":
            first = len(fields)
            for off, c, ln in k[2]:
                fields.append(f"{{static_cast<int32_t>({off}), {index[c]}, {{{ln[0]}, static_cast<uint8_t>({ln[1]}), {ln[2]}, static_cast<int32_t>({ln[3]}), static_cast<uint32_t>({ln[4]})}}}}")
            types.append(f"{{kStruct, 0, {len(k[2])}, static_cast<int32_t>({k[1]}), {first}, 0, -1}}")
    w("inline constexpr Type kTypes[] = {\n    " + ",\n    ".join(types) + "\n};")
    w("inline constexpr Field kFields[] = {\n    " + (",\n    ".join(fields) or "{0, 0, {0, 0, 0, 0, 0}}") + "\n};")
    w("inline constexpr uint32_t kVariants[] = {0};")
    args_out, calls = [], []
    for fid, (fn, args) in enumerate(fn_list):
        a0 = len(args_out)
        for i, t, ln in args:
            args_out.append(f"{{{i}, {index[t]}, {{{ln[0]}, static_cast<uint8_t>({ln[1]}), {ln[2]}, static_cast<int32_t>({ln[3]}), static_cast<uint32_t>({ln[4]})}}}}")
        calls.append(f"{{{fid}, 0, 0, {a0}, {len(args)}, 0, 0}},  // {fn}")
    w("inline constexpr Arg kArgs[] = {\n    " + ",\n    ".join(args_out) + "\n};")
    w("inline constexpr Key kKeys[] = {{0, 0, 0}};")
    # One description per function: nothing depends on what kind of fd an
    # argument is (Linux's syzkaller variants do; see gen_table.py).
    w("inline constexpr Cond kConds[] = {{0, 0, -1}};")
    w("inline constexpr Call kCalls[] = {\n    " + "\n    ".join(calls) + "\n};")
    w("inline constexpr NrRange kByNr[] = {\n    " + ",\n    ".join(f"{{{i}, 1}}" for i in range(len(fn_list))) + "\n};")
    w("inline constexpr long kIoctlNr = -2;  // ioctl: a hand-written wrapper (variadic) with the fallback")
    for fid, (fn, _) in enumerate(fn_list):
        w(f"inline constexpr long kNr_{fn} = {fid};")
    open(out_table, "w").write("\n".join(L) + "\n")
    # X$NOCANCEL: the non-cancelable variant libSystem's own dylibs call
    # (libsystem_c's stdio __sread / __swrite call read$NOCANCEL /
    # write$NOCANCEL through their stubs). Same prototype and description as
    # X; only non-variadic ones (the variadic open / fcntl are hand-written).
    nocancel = [(fid, fn) for fid, (fn, _) in enumerate(fn_list)
                if f"{fn}$NOCANCEL" in names and not funcs[fn]["variadic"]]
    with open(out_fns, "w") as f:
        f.write("// GENERATED by tools/sysguard/gen_darwin.py -- do not edit.\n")
        for fid, (fn, _) in enumerate(fn_list):
            if fn not in handwrapped:
                f.write(f"SG_DARWIN_FN({fn}, {fid})\n")
            else:  # id for smash's hand-written interposer (src/smash_heap.cpp)
                f.write(f"SG_DARWIN_NR({fn}, {fid})\n")
        for fid, fn in nocancel:
            f.write(f"SG_DARWIN_NC({fn}, {fid})\n")
    print(f"{len(funcs)} prototypes: {len(fn_list)} guarded functions ({len(nocancel)} $NOCANCEL), {len(order)} types, "
          f"{len(fields)} fields; skipped {stats}", file=sys.stderr)


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""darwin_extract.py <ast.json> <libsystem_kernel.tbd> <out.json>

Prototypes of the public functions libsystem_kernel exports (arm64-macos),
from clang's JSON AST dump of tools/sysguard/darwin_protos.c:
  {"name": {"ret": "ssize_t", "params": [["fd", "int"], ["buf", "void *"], ...],
            "variadic": false, "header": "..."}}
"""
import json, re, sys


def exports(tbd):
    text = open(tbd).read()
    syms = set()
    # every exports block whose targets include arm64-macos
    for m in re.finditer(r"- targets:\s*\[([^\]]*)\]\s*symbols:\s*\[([^\]]*)\]", text):
        if "arm64-macos" not in m.group(1):
            continue
        for s in re.findall(r"'?([_$A-Za-z0-9.]+)'?", m.group(2)):
            syms.add(s)
    return {s[1:] for s in syms if s.startswith("_") and not s.startswith("__")}


def main():
    ast = json.load(open(sys.argv[1]))
    names = exports(sys.argv[2])
    out = {}

    def visit(n):
        if n.get("kind") == "FunctionDecl" and n.get("name") in names and n["name"] not in out:
            params = []
            for c in n.get("inner", []):
                if c.get("kind") == "ParmVarDecl":
                    t = c.get("type", {})
                    params.append([c.get("name", f"p{len(params)}"), t.get("desugaredQualType", t.get("qualType", "")),
                                   t.get("qualType", "")])
            ft = n.get("type", {}).get("qualType", "")
            out[n["name"]] = {"ret": ft.split("(")[0].strip(), "params": params, "variadic": "..." in ft,
                              "type": ft}
        for c in n.get("inner", []) or []:
            visit(c)

    visit(ast)
    json.dump(out, open(sys.argv[3], "w"), indent=1, sort_keys=True)
    print(f"{len(names)} exports, {len(out)} with prototypes, {len(names) - len(out)} without", file=sys.stderr)


if __name__ == "__main__":
    main()

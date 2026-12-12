#!/bin/sh
# LargeAlloc::allocate and ::deallocate start on a 64-byte boundary in the
# built library (the aligned(64) on them in src/core/large_alloc.h; what an
# unaligned one cost is in agents/performance.md, "Large-block entries on a
# line"), and so do the two entries every malloc and free past the small
# sizes goes through on its way there, SmashFastRedirect::mallocFull and
# ::freeFull (src/smash_heap.cpp). They are local symbols, so this reads the
# symbol table with nm instead of asking the loader. A .cold or .part piece
# is not the entry.
# Exit 77 where the library has no symbol table to read or the compiler kept
# none of them as a function of its own: nothing is placed that could be
# checked.
#   check_large_entry_align.sh <nm> <libsmash>
nm="$1"; lib="$2"
[ -f "$lib" ] || { echo "FAIL: no library at $lib"; exit 1; }
syms=$("$nm" --defined-only "$lib" 2>/dev/null |
       grep -E ' [tTwW] (_ZN5smash10LargeAlloc(8allocateE|10deallocateE)|_ZN17SmashFastRedirect(10mallocFullE|8freeFullE))' |
       grep -v -E '\.cold|\.part')
if [ -z "$syms" ]; then
    echo "SKIP: $lib has none of the large-block entries as a function of its own"
    exit 77
fi
bad=0; n=0
while read -r addr _ name; do
    n=$((n + 1))
    low=$(( 0x$addr % 64 ))
    if [ "$low" -ne 0 ]; then
        echo "FAIL: $name at 0x$addr is $low bytes into its cache line"
        bad=1
    fi
done <<EOT
$syms
EOT
[ "$bad" -eq 0 ] || exit 1
echo "test_large_entry_align: $n entries on a 64-byte boundary: PASS"

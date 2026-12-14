// smash/src/integrations/moz_replace_malloc.inc - Firefox replace-malloc hook
//
// Firefox ships its own allocator, mozjemalloc. On Linux it is linked into the
// firefox executable, which comes first in symbol lookup, so an LD_PRELOAD'd
// malloc never sees Firefox's (or its libraries') allocations. On macOS it is
// in libmozglue, which XUL binds to directly: DYLD-interposing libSystem then
// MIXES allocators -- system frameworks get smash memory that XUL frees with
// mozjemalloc, which reads a chunk header out of smash's arena and crashes
// (measured: Firefox 161 parent, SIGSEGV in libmozglue free; any allocator not
// layered on the default zone hits this).
//
// Firefox builds with --enable-replace-malloc (the default on Nightly; NOT on
// release) look up a weak `replace_init(malloc_table_t*, ReplaceMallocBridge**)`
// in the global scope at mozjemalloc init (memory/build/replace_malloc.h). The
// table holds mozjemalloc's own functions; a replace library edits it in place.
// Defining replace_init here makes "LD_PRELOAD=libsmash.so firefox" (or
// DYLD_INSERT_LIBRARIES on macOS) route every mozjemalloc caller through smash.
//
// Ownership: smash already forwards every pointer it does not own (free,
// realloc, malloc_usable_size) and its large-only small allocations to
// g_system_alloc. Here g_system_alloc is pinned to mozjemalloc's ORIGINAL
// entries, so inside Firefox "the system allocator" is mozjemalloc: a pointer
// is either smash's or mozjemalloc's, and each goes back to its owner.
//
// Only the first ten table slots (malloc base + extra groups,
// memory/build/malloc_decls.h) are replaced; the jemalloc_* introspection and
// moz_arena_* functions stay mozjemalloc's. Their order is stable across
// releases; the rest of the table is never touched.
//
// SMASH_MOZ_REPLACE=0 leaves the table untouched (mozjemalloc as usual).
//
// Ordering: the pin must happen before smash hands out ANY system-allocator
// memory, or a pointer from the pre-pin system allocator (glibc) is later
// forwarded to mozjemalloc. smash itself allocates early: its constructor
// starts the compressor threads, and alloc8's pthread_create wrapper
// xxmalloc's a 16-byte ThreadWrapper (large-only: a system block, freed by the
// new thread after a later pin -> the host's free gets a glibc pointer). With
// AL2023's libstdc++ this cannot happen: its emergency-EH-pool constructor
// mallocs through the host before libsmash's constructors run, so the host
// (and replace_init) initialize first -- measured with tests/moz_replace_host,
// and firefox-bin links libstdc++ dynamically too. A runtime where nothing
// allocates before libsmash initializes (e.g. a libstdc++ with a static EH
// pool) would open the window, so as a cheap guard, at constructor priority
// 45 (before resolve() at 50 and every thread) smash_mozreplace_prime() looks
// up the GLOBAL malloc; if another object defines it (Firefox's executable on
// Linux), one malloc/free through it runs the host's lazy init first.

namespace smash_mozreplace {

// Prefix of mozjemalloc's malloc_table_t: MALLOC_FUNCS_MALLOC_BASE then
// MALLOC_FUNCS_MALLOC_EXTRA, in malloc_decls.h order.
struct MallocTablePrefix {
    void* (*malloc)(size_t);
    void* (*calloc)(size_t, size_t);
    void* (*realloc)(void*, size_t);
    void (*free)(void*);
    void* (*memalign)(size_t, size_t);
    int (*posix_memalign)(void**, size_t, size_t);
    void* (*aligned_alloc)(size_t, size_t);
    void* (*valloc)(size_t);
    size_t (*malloc_usable_size)(const void*);  // usable_ptr_t: const void* (Darwin) / void*
    size_t (*malloc_good_size)(size_t);
};

static MallocTablePrefix g_orig;   // mozjemalloc's entries, kept for introspection
static bool g_installed = false;

// Each entry is the app-facing frame, so it records the caller hint the way
// alloc8's wrappers do (call-site arena routing). Inside Firefox the immediate
// caller is mozjemalloc's exported malloc(); when that tail-calls through the
// table (it does in release-style builds) the hint is the real call site.
static void* r_malloc(size_t n) { ALLOC8_SET_CALLER_RA(); return xxmalloc(n); }
static void* r_calloc(size_t c, size_t n) { ALLOC8_SET_CALLER_RA(); return xxcalloc(c, n); }
static void* r_realloc(void* p, size_t n) { ALLOC8_SET_CALLER_RA(); return xxrealloc(p, n); }
static void r_free(void* p) { if (p) xxfree(p); }
static void* r_memalign(size_t a, size_t n) { ALLOC8_SET_CALLER_RA(); return xxmemalign(a, n); }
static int r_posix_memalign(void** out, size_t a, size_t n) {
    ALLOC8_SET_CALLER_RA();
    if (a < sizeof(void*) || (a & (a - 1)) != 0) return EINVAL;
    void* p = xxmemalign(a, n);
    if (!p) return ENOMEM;
    *out = p;
    return 0;
}
static void* r_aligned_alloc(size_t a, size_t n) { ALLOC8_SET_CALLER_RA(); return xxmemalign(a, n); }
static void* r_valloc(size_t n) { ALLOC8_SET_CALLER_RA(); return xxmemalign(smash::kPageSize, n); }
static size_t r_malloc_usable_size(const void* p) {
    return p ? xxmalloc_usable_size(const_cast<void*>(p)) : 0;
}
// Any value >= n that malloc(n) can satisfy is a valid answer.
static size_t r_malloc_good_size(size_t n) { return n; }

}  // namespace smash_mozreplace

// Exported (Linux version script, default visibility on macOS). Called at most
// once, by mozjemalloc's init, before any allocation is handed out.
extern "C" __attribute__((visibility("default")))
void replace_init(void* table, void** /*bridge*/) {
    using namespace smash_mozreplace;
    const char* off = std::getenv("SMASH_MOZ_REPLACE");
    if (off && off[0] == '0') return;
    if (!table || g_installed) return;
    auto* t = static_cast<MallocTablePrefix*>(table);
    g_orig = *t;

    // mozjemalloc becomes smash's "system allocator" (see header comment).
    smash::g_system_alloc.malloc = g_orig.malloc;
    smash::g_system_alloc.free = g_orig.free;
    smash::g_system_alloc.calloc = g_orig.calloc;
    smash::g_system_alloc.realloc = g_orig.realloc;
    smash::g_system_alloc.posix_memalign = g_orig.posix_memalign;
    smash::g_system_alloc.malloc_size = g_orig.malloc_usable_size;
    smash::g_system_alloc.pinned = true;

    t->malloc = r_malloc;
    t->calloc = r_calloc;
    t->realloc = r_realloc;
    t->free = r_free;
    t->memalign = r_memalign;
    t->posix_memalign = r_posix_memalign;
    t->aligned_alloc = r_aligned_alloc;
    t->valloc = r_valloc;
    t->malloc_usable_size = r_malloc_usable_size;
    t->malloc_good_size = r_malloc_good_size;
    g_installed = true;

    const char* banner = std::getenv("SMASH_BANNER");
    if (banner && banner[0] == '1') {
        char buf[160];
        int n = smash::safe_snprintf(buf, sizeof(buf),
            "[smash] mozjemalloc replace_init: smash serves malloc in pid=%d "
            "(mozjemalloc kept for foreign pointers)\n", (int)getpid());
        if (n > 0) (void)!write(2, buf, (size_t)n);
    }
}

#if defined(__linux__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wprio-ctor-dtor"
// See "Ordering" above. Runs before smash_resolve_system_alloc (50).
__attribute__((constructor(45)))
static void smash_mozreplace_prime() {
    const char* off = std::getenv("SMASH_MOZ_REPLACE");
    if (off && off[0] == '0') return;
    using MallocP = void* (*)(size_t);
    using FreeP = void (*)(void*);
    // dlsym can allocate (glibc < 2.34: a dlerror record), and in an ordinary
    // preload that allocation is libsmash's own calloc, before the heap may
    // be built: it comes from the early arena, as in resolve().
    smash::early::Window early_window;
    auto gm = reinterpret_cast<MallocP>(dlsym(RTLD_DEFAULT, "malloc"));
    auto gf = reinterpret_cast<FreeP>(dlsym(RTLD_DEFAULT, "free"));
    if (!gm || !gf) return;
    Dl_info self{}, libc{}, host{};
    if (!dladdr(reinterpret_cast<void*>(&smash_mozreplace_prime), &self) ||
        !dladdr(reinterpret_cast<void*>(gm), &host))
        return;
    if (host.dli_fbase == self.dli_fbase) return;   // ours: ordinary LD_PRELOAD
    auto libc_malloc = reinterpret_cast<void*>(dlsym(RTLD_NEXT, "malloc"));
    if (libc_malloc && dladdr(libc_malloc, &libc) && host.dli_fbase == libc.dli_fbase)
        return;                                     // libc's: no host allocator
    gf(gm(1));   // a host allocator: run its init now (replace_init pins)
}
#pragma GCC diagnostic pop
#endif

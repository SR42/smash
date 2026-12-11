// FaultHandler::releaseAltStackForThread() leaves the thread without smash's
// alternate signal stack before it unmaps the memory (from upstream #141; the
// functions and the cases are this branch's). A stack that is registered and
// not mapped turns the thread's next signal into a kill.
//
//   * a thread with no stack of its own: after the release none is registered;
//   * a thread that had registered one before smash's was installed: after
//     the release the kernel has the application's again;
//   * in both, smash's mapping is gone (the address can be mapped anew).
//
// Linux only: smash gives a thread an alternate stack nowhere else.
#include "vm/fault_handler.h"

#include <pthread.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>

#if defined(__linux__)
namespace {
int g_failures = 0;
#define CHECK(c, ...) do { if (!(c)) { fprintf(stderr, "FAIL: " __VA_ARGS__); fputc('\n', stderr); ++g_failures; } } while (0)

using smash::vm::FaultHandler;

// The kernel's view, not the interposed function's.
stack_t kernelStack() {
    stack_t cur{};
    if (syscall(SYS_sigaltstack, nullptr, &cur) != 0) cur.ss_flags = -1;
    return cur;
}
bool mapped(void* p) {
    unsigned char v = 0;
    return mincore(p, 4096, &v) == 0;
}

void* body(void* arg) {
    const bool with_app_stack = arg != nullptr;
    static char app_stack[4][64 << 10];
    static int next = 0;
    char* const mine = app_stack[__atomic_fetch_add(&next, 1, __ATOMIC_RELAXED) & 3];
    stack_t cur = kernelStack();
    CHECK(cur.ss_flags & SS_DISABLE, "a new thread already has an alternate stack");
    if (with_app_stack) {
        stack_t ss{};
        ss.ss_sp = mine;
        ss.ss_size = sizeof(app_stack[0]);
        CHECK(syscall(SYS_sigaltstack, &ss, nullptr) == 0, "the application's sigaltstack failed");
    }
    FaultHandler::ensureAltStackForThread();
    void* const base = smash::vm::g_altstack_base;
    CHECK(base != nullptr, "ensureAltStackForThread installed nothing");
    if (!base) return nullptr;
    cur = kernelStack();
    CHECK(!(cur.ss_flags & SS_DISABLE) && cur.ss_sp == base, "smash's stack is not the registered one after the install");
    FaultHandler::releaseAltStackForThread();
    cur = kernelStack();
    if (with_app_stack) {
        CHECK(!(cur.ss_flags & SS_DISABLE) && cur.ss_sp == mine,
              "after the release the kernel has sp=%p flags=%d, not the application's stack %p",
              cur.ss_sp, cur.ss_flags, static_cast<void*>(mine));
    } else {
        CHECK(cur.ss_flags & SS_DISABLE,
              "a stack is still registered after the release (sp=%p flags=%d, smash's was %p)",
              cur.ss_sp, cur.ss_flags, base);
    }
    CHECK(cur.ss_sp != base || (cur.ss_flags & SS_DISABLE), "smash's stack is still the registered one");
    CHECK(smash::vm::g_altstack_base == nullptr, "the release kept the stack");
    CHECK(!mapped(base), "smash's stack at %p is still mapped after the release", base);
    return nullptr;
}
}  // namespace

int main() {
    for (int i = 0; i < 8; ++i) {
        pthread_t t;
        if (pthread_create(&t, nullptr, body, (i & 1) ? &t : nullptr) != 0) { fprintf(stderr, "FAIL: pthread_create\n"); return 1; }
        pthread_join(t, nullptr);
    }
    if (g_failures) { fprintf(stderr, "test_altstack_release: %d failure(s)\n", g_failures); return 1; }
    printf("test_altstack_release: PASS\n");
    return 0;
}
#else
int main() {
    printf("SKIP: smash installs an alternate signal stack on Linux only\n");
    return 77;
}
#endif

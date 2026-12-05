// smash/src/util/thread_signals.h - signal mask for smash's background threads
#pragma once

#include <pthread.h>
#include <signal.h>

namespace smash {

// Block asynchronous signals on a smash background thread (compressor
// coordinator/helpers, VmRegion decommit drainer) so a process-directed
// signal (an app's shutdown SIGUSR2/SIGTERM) is never absorbed by it instead
// of reaching an application thread.
//
// Every SYNCHRONOUS signal stays unblocked: SIGSEGV/SIGBUS (smash's own fault
// handling), SIGABRT/SIGFPE/SIGILL, and SIGSYS/SIGTRAP. A synchronous signal
// that arrives blocked is force-delivered with the default action and kills
// the process. SIGSYS matters under sandboxes: a seccomp filter answering a
// syscall with SECCOMP_RET_TRAP expects its SIGSYS handler to emulate it
// (Firefox's content sandbox brokers openat), and smash's threads make such
// syscalls themselves -- with SIGSYS blocked every Firefox content process
// under LD_PRELOAD=libsmash died "on signal 31" (tests/seccomp_trap_test.cpp).
inline void blockAsyncSignalsOnSmashThread() {
    sigset_t set;
    sigfillset(&set);
    sigdelset(&set, SIGSEGV);
    sigdelset(&set, SIGBUS);
    sigdelset(&set, SIGABRT);
    sigdelset(&set, SIGFPE);
    sigdelset(&set, SIGILL);
    sigdelset(&set, SIGTRAP);
#ifdef SIGSYS
    sigdelset(&set, SIGSYS);
#endif
    pthread_sigmask(SIG_BLOCK, &set, nullptr);
}

}  // namespace smash

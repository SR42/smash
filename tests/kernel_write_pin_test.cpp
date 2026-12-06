// kernel_write_pin_test.cpp — kernel writes into smash pages after an
// irreversible step (src/wait_pin.h, KernelGuard).
//
// Some kernel operations consume something first and write user memory
// afterwards. A fault on that write is NOT delivered to smash's handler: the
// kernel returns an error, and what it consumed is gone, so the EFAULT /
// MACH_RCV_INVALID_DATA retry the syscall wrappers used to do cannot help.
// Each case below parks the buffer the kernel will write until smash has made
// it unwritable (compressed or PROT_READ-monitored), then triggers the
// operation and checks that nothing was lost:
//
//   mach_rcv_aux    (macOS) a MACH_RCV_VOUCHER receive into a STACK buffer;
//                   the kernel also writes libsyscall's per-thread aux
//                   buffer, which libsyscall mallocs (smash memory). Firefox:
//                   CoreFoundation run loops lost messages and trapped in
//                   __CFRunLoopServiceMachPort.
//   mach_rcv_heap   (macOS) a mach_msg receive into a heap buffer.
//   kevent_list     (macOS) kevent64 with the event list on the heap; an
//                   EV_CLEAR event is consumed before the copyout. Firefox:
//                   the IPC I/O thread (MessagePumpKqueue::events_) lost its
//                   wakeup and the parent hung waiting for a child launch.
//   kevent_machrcv  (macOS) EVFILT_MACHPORT + MACH_RCV_MSG receiving into a
//                   heap buffer registered earlier (MessagePumpKqueue's
//                   wakeup_buffer_).
//   recvmsg_control (both) SCM_RIGHTS with msg_control on the heap: the data
//                   and the descriptor are consumed, then msg_control is
//                   written. Firefox: "Message needs unreceived descriptors"
//                   in IPC::ChannelPosix, the channel torn down.
//
// Runs under libsmash_testhooks (smash_test_page_state). Exit 0 = pass.
// Before the fix every case fails (a lost message / event / descriptor);
// SMASH_KPIN=0 restores the pre-fix behaviour as a negative control.
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <sys/event.h>
#endif

namespace {

constexpr size_t kBig = 2u << 20;  // >= 1 MiB: smash's VmRegion in both modes

int (*page_state)(const void*) = nullptr;

double now() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}
void sleepMs(int ms) {
    timespec ts{ms / 1000, (ms % 1000) * 1000000L};
    nanosleep(&ts, nullptr);
}

// Wait until the kernel cannot write the page under p. Nothing in this
// process may touch it meanwhile.
bool waitUnwritable(const void* p, const char* what, int secs = 60) {
    const double end = now() + secs;
    int st = -1;
    while (now() < end) {
        st = page_state ? page_state(p) : -1;
#ifdef __APPLE__
        mach_vm_address_t a = reinterpret_cast<uintptr_t>(p);
        mach_vm_size_t sz = 0;
        vm_region_basic_info_data_64_t info;
        mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t obj;
        if (mach_vm_region(mach_task_self(), &a, &sz, VM_REGION_BASIC_INFO_64,
                           reinterpret_cast<vm_region_info_t>(&info), &cnt, &obj) == KERN_SUCCESS &&
            a <= reinterpret_cast<uintptr_t>(p) && !(info.protection & VM_PROT_WRITE)) {
            printf("  %s: page unwritable (prot=%d, smash state=%d)\n", what, info.protection, st);
            return true;
        }
#else
        if (st == 2) {  // COMPRESSED; give the deferred sweeper time to reclaim it
            sleepMs(1500);
            printf("  %s: page compressed (smash state=%d)\n", what, page_state(p));
            return true;
        }
#endif
        sleepMs(20);
    }
    printf("  %s: page never became unwritable in %d s (smash state=%d)\n", what, secs, st);
    return false;
}

void* bigBuffer() {
    auto* p = static_cast<char*>(malloc(kBig));
    if (!p) { perror("malloc"); exit(2); }
    memset(p, 0, 4096);  // commit the first page (zeros: compresses)
    return p;
}

// ── recvmsg with SCM_RIGHTS, msg_control on the heap ────────────────────
int caseRecvmsgControl() {
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) { perror("socketpair"); return 2; }
    char* cbuf = static_cast<char*>(bigBuffer());
    if (!waitUnwritable(cbuf, "msg_control")) return 3;

    int pass = dup(1);
    char payload[100];
    memset(payload, 'A', sizeof payload);
    iovec siov{payload, sizeof payload};
    alignas(cmsghdr) char sc[CMSG_SPACE(sizeof(int))];
    msghdr sm{};
    sm.msg_iov = &siov; sm.msg_iovlen = 1; sm.msg_control = sc; sm.msg_controllen = sizeof sc;
    cmsghdr* c = CMSG_FIRSTHDR(&sm);
    c->cmsg_level = SOL_SOCKET; c->cmsg_type = SCM_RIGHTS; c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &pass, sizeof(int));
    if (sendmsg(sv[0], &sm, 0) != (ssize_t)sizeof payload) { perror("sendmsg"); return 2; }
    if (send(sv[0], "BBBBBB", 6, 0) != 6) { perror("send"); return 2; }

    char data[100];
    iovec riov{data, sizeof data};
    msghdr rm{};
    rm.msg_iov = &riov; rm.msg_iovlen = 1; rm.msg_control = cbuf; rm.msg_controllen = CMSG_SPACE(sizeof(int));
    ssize_t r = recvmsg(sv[1], &rm, MSG_DONTWAIT);
    int e = errno;
    int fds = 0;
    if (r > 0)
        for (cmsghdr* cc = CMSG_FIRSTHDR(&rm); cc; cc = CMSG_NXTHDR(&rm, cc))
            if (cc->cmsg_level == SOL_SOCKET && cc->cmsg_type == SCM_RIGHTS) ++fds;
    printf("  recvmsg: ret=%zd errno=%d first='%c' fds=%d flags=%#x\n", r, r < 0 ? e : 0, r > 0 ? data[0] : '?', fds,
           rm.msg_flags);
    if (r != (ssize_t)sizeof payload || data[0] != 'A' || fds != 1) {
        printf("FAIL recvmsg_control: the first message or its descriptor was lost\n");
        return 1;
    }
    printf("PASS recvmsg_control\n");
    return 0;
}

#ifdef __APPLE__
mach_port_t newPort() {
    mach_port_t p = MACH_PORT_NULL;
    mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &p);
    mach_port_insert_right(mach_task_self(), p, p, MACH_MSG_TYPE_MAKE_SEND);
    return p;
}
struct Msg {
    mach_msg_header_t h;
    char data[32];
};
struct RcvBuf {
    mach_msg_header_t h;
    char data[32];
    mach_msg_max_trailer_t t;
    char pad[256];
};
void sendMsg(mach_port_t port, int id) {
    Msg m{};
    m.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
    m.h.msgh_size = sizeof m;
    m.h.msgh_remote_port = port;
    m.h.msgh_id = id;
    strcpy(m.data, "payload");
    kern_return_t kr = mach_msg(&m.h, MACH_SEND_MSG, sizeof m, 0, MACH_PORT_NULL, 0, MACH_PORT_NULL);
    if (kr) printf("  send failed %#x\n", kr);
}

void* tsdAux() {
    uint64_t tsd;
    __asm__("mrs %0, TPIDRRO_EL0" : "=r"(tsd));
    tsd &= ~uint64_t{7};
    return reinterpret_cast<void**>(tsd)[123];  // __TSD_MACH_MSG_AUX
}

// Receiver thread for the mach cases: one receive, result published.
struct Rcv {
    mach_port_t port = MACH_PORT_NULL;
    void* buf = nullptr;  // receive buffer (nullptr: on the thread's stack)
    std::atomic<int> phase{0};  // 1 = aux published, 2 = go, 3 = done
    void* aux = nullptr;
    kern_return_t kr = 0;
    int id = 0;
    char first = 0;
};
void* rcvThread(void* arg) {
    auto* r = static_cast<Rcv*>(arg);
    RcvBuf stackbuf;
    // Instantiate libsyscall's aux buffer (first MACH_RCV_VOUCHER receive).
    (void)mach_msg(&stackbuf.h, MACH_RCV_MSG | MACH_RCV_VOUCHER | MACH_RCV_TIMEOUT, 0, sizeof stackbuf, r->port, 1,
                   MACH_PORT_NULL);
    r->aux = tsdAux();
    r->phase.store(1);
    while (r->phase.load() != 2) sleepMs(5);
    auto* b = r->buf ? static_cast<RcvBuf*>(r->buf) : &stackbuf;
    // The heap case leaves MACH_RCV_VOUCHER off, so only its own buffer is
    // in play; the aux case receives into the stack and needs it.
    const mach_msg_option_t opt = MACH_RCV_MSG | MACH_RCV_TIMEOUT | (r->buf ? 0 : MACH_RCV_VOUCHER);
    r->kr = mach_msg(&b->h, opt, 0, sizeof(RcvBuf), r->port, 4000, MACH_PORT_NULL);
    if (r->kr == KERN_SUCCESS) { r->id = b->h.msgh_id; r->first = b->data[0]; }
    r->phase.store(3);
    return nullptr;
}

int machRcv(bool heap) {
    const char* name = heap ? "mach_rcv_heap" : "mach_rcv_aux";
    Rcv r;
    r.port = newPort();
    if (heap) r.buf = bigBuffer();
    pthread_t t;
    pthread_create(&t, nullptr, rcvThread, &r);
    while (r.phase.load() < 1) sleepMs(5);
    const void* target = heap ? r.buf : r.aux;
    printf("  aux=%p smash_state(aux)=%d target=%p\n", r.aux, page_state ? page_state(r.aux) : -1, target);
    if (!target || (page_state && page_state(target) < 0)) {
        printf("FAIL %s: the buffer the kernel writes is not smash memory (nothing to test)\n", name);
        return 3;
    }
    if (!waitUnwritable(target, heap ? "receive buffer" : "libsyscall aux buffer")) return 3;
    r.phase.store(2);
    sleepMs(300);  // receiver is inside mach_msg
    sendMsg(r.port, 0x5150);
    pthread_join(t, nullptr);
    printf("  receive: kr=%#x (%s) id=%#x first='%c'\n", r.kr, mach_error_string(r.kr), r.id, r.first ? r.first : '?');
    if (r.kr != KERN_SUCCESS || r.id != 0x5150 || r.first != 'p') {
        printf("FAIL %s: message lost\n", name);
        return 1;
    }
    printf("PASS %s\n", name);
    return 0;
}

int caseKeventList() {
    int kq = kqueue();
    int pp[2];
    if (kq < 0 || pipe(pp) != 0) { perror("kqueue/pipe"); return 2; }
    kevent64_s ch{};
    EV_SET64(&ch, pp[0], EVFILT_READ, EV_ADD | EV_CLEAR, 0, 0, 0, 0, 0);
    if (kevent64(kq, &ch, 1, nullptr, 0, 0, nullptr) != 0) { perror("kevent64 add"); return 2; }
    auto* list = static_cast<kevent64_s*>(bigBuffer());
    if (!waitUnwritable(list, "event list")) return 3;
    std::atomic<int> got{-2};
    struct A { int kq; kevent64_s* list; std::atomic<int>* got; } a{kq, list, &got};
    pthread_t t;
    pthread_create(&t, nullptr, [](void* p) -> void* {
        auto* a = static_cast<A*>(p);
        timespec to{4, 0};
        int n = kevent64(a->kq, nullptr, 0, a->list, 8, 0, &to);
        a->got->store(n < 0 ? -errno : n);
        return nullptr;
    }, &a);
    sleepMs(300);
    if (write(pp[1], "x", 1) != 1) { perror("write"); return 2; }
    pthread_join(t, nullptr);
    printf("  kevent64: %d event(s)\n", got.load());
    if (got.load() != 1 || list[0].ident != static_cast<uint64_t>(pp[0])) {
        printf("FAIL kevent_list: the EV_CLEAR event was lost\n");
        return 1;
    }
    printf("PASS kevent_list\n");
    return 0;
}

int caseKeventMachRcv() {
    int kq = kqueue();
    mach_port_t port = newPort();
    auto* buf = static_cast<RcvBuf*>(bigBuffer());
    // Park the receive buffer until smash has made it unwritable, THEN
    // register it (Firefox registers once at startup; the buffer goes cold
    // while registered and the next wakeup lands in it).
    if (!waitUnwritable(buf, "MACH_RCV_MSG buffer")) return 3;
    kevent64_s ch{};
    EV_SET64(&ch, port, EVFILT_MACHPORT, EV_ADD, MACH_RCV_MSG, 0, 0, reinterpret_cast<uint64_t>(buf), sizeof(RcvBuf));
    if (kevent64(kq, &ch, 1, nullptr, 0, 0, nullptr) != 0) { perror("kevent64 add"); return 2; }
    // No idle wait here: on macOS a page that stays cold moves on to
    // COMPRESSED_SHADOW, which is accessible again, and hides the bug.
    std::atomic<int> got{-2};
    kevent64_s ev{};
    struct A { int kq; kevent64_s* ev; std::atomic<int>* got; } a{kq, &ev, &got};
    pthread_t t;
    pthread_create(&t, nullptr, [](void* p) -> void* {
        auto* a = static_cast<A*>(p);
        timespec to{4, 0};
        int n = kevent64(a->kq, nullptr, 0, a->ev, 1, 0, &to);
        a->got->store(n < 0 ? -errno : n);
        return nullptr;
    }, &a);
    sleepMs(300);
    sendMsg(port, 0x5151);
    pthread_join(t, nullptr);
    printf("  kevent64: %d event(s) fflags=%#x data=%#llx; buffer id=%#x first='%c'\n", got.load(), ev.fflags,
           (unsigned long long)ev.data, buf->h.msgh_id, buf->data[0] ? buf->data[0] : '?');
    if (got.load() != 1 || ev.fflags != MACH_MSG_SUCCESS || buf->h.msgh_id != 0x5151 || buf->data[0] != 'p') {
        printf("FAIL kevent_machrcv: the message received into the registered buffer was lost\n");
        return 1;
    }
    printf("PASS kevent_machrcv\n");
    return 0;
}
#endif

}  // namespace

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 2) { fprintf(stderr, "usage: %s <case>\n", argv[0]); return 2; }
    page_state = reinterpret_cast<int (*)(const void*)>(dlsym(RTLD_DEFAULT, "smash_test_page_state"));
    if (!page_state) {
        printf("FAIL: smash_test_page_state not found (run under libsmash_testhooks)\n");
        return 2;
    }
    const char* c = argv[1];
    printf("case %s (SMASH_KPIN=%s)\n", c, getenv("SMASH_KPIN") ? getenv("SMASH_KPIN") : "default");
    if (!strcmp(c, "recvmsg_control")) return caseRecvmsgControl();
#ifdef __APPLE__
    if (!strcmp(c, "mach_rcv_aux")) return machRcv(false);
    if (!strcmp(c, "mach_rcv_heap")) return machRcv(true);
    if (!strcmp(c, "kevent_list")) return caseKeventList();
    if (!strcmp(c, "kevent_machrcv")) return caseKeventMachRcv();
#endif
    fprintf(stderr, "unknown case %s\n", c);
    return 2;
}

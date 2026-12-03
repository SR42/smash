// Rust std futex waiters on smash memory (issue #147). std's Condvar, Mutex
// and thread::park wait with libc's syscall(SYS_futex), which the pthread
// wrappers never see. Run under futex_interrupt_driver, which stops and
// ptrace-attaches this process while the waiters' pages are cold.
//
// std treats a futex_wait that fails with EFAULT like a spurious wakeup, so
// the observable symptom is a wakeup with the predicate still false: that is
// what this program counts (an uninterrupted, unsignaled futex wait never
// returns spuriously here). Exit 1 if any happened.
//
// Waiters: a (Mutex<bool>, Condvar) placed in the middle of a 2 MiB
// compressible buffer (smash memory in both modes) and one in a small Box
// (slab memory in full mode), plus a thread::park waiter.
use std::io::BufRead;
use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};
use std::sync::{Arc, Condvar, Mutex};
use std::thread;

struct Pair {
    m: Mutex<bool>,
    c: Condvar,
}

static SPURIOUS: AtomicUsize = AtomicUsize::new(0);
static PARK_GO: AtomicBool = AtomicBool::new(false);

struct Ptr(*const Pair);
unsafe impl Send for Ptr {}

fn wait_on(p: &Pair) {
    let mut g = p.m.lock().unwrap();
    while !*g {
        g = p.c.wait(g).unwrap();
        if !*g {
            SPURIOUS.fetch_add(1, Ordering::SeqCst);
        }
    }
}

fn main() {
    // 2 MiB of compressible bytes; one Pair written into its middle.
    let mut big: Vec<u8> = vec![0x5a; 2 << 20];
    let off = (big.len() / 2 + 63) & !63;
    let slot = unsafe { big.as_mut_ptr().add(off) as *mut Pair };
    unsafe { slot.write(Pair { m: Mutex::new(false), c: Condvar::new() }) };
    let in_big = Ptr(slot as *const Pair);
    // Small heap objects around a boxed Pair.
    let mut filler = Vec::new();
    for _ in 0..64 {
        filler.push(Box::new([0u8; 64]));
    }
    let small: Arc<Pair> = Arc::new(Pair { m: Mutex::new(false), c: Condvar::new() });

    let t1 = thread::spawn(move || {
        let p = in_big;
        wait_on(unsafe { &*p.0 });
    });
    let s2 = small.clone();
    let t2 = thread::spawn(move || wait_on(&s2));
    let t3 = thread::spawn(|| {
        while !PARK_GO.load(Ordering::SeqCst) {
            thread::park();
            if !PARK_GO.load(Ordering::SeqCst) {
                SPURIOUS.fetch_add(1, Ordering::SeqCst);
            }
        }
    });
    println!("ready");

    // The driver writes a line once it has interrupted us.
    let mut line = String::new();
    let _ = std::io::stdin().lock().read_line(&mut line);

    for p in [unsafe { &*slot as &Pair }, &*small] {
        *p.m.lock().unwrap() = true;
        p.c.notify_all();
    }
    PARK_GO.store(true, Ordering::SeqCst);
    t3.thread().unpark();
    t1.join().unwrap();
    t2.join().unwrap();
    t3.join().unwrap();
    drop(filler);
    let n = SPURIOUS.load(Ordering::SeqCst);
    if n > 0 {
        eprintln!("FAIL: {} wakeup(s) with the predicate false (futex wait EFAULT)", n);
        std::process::exit(1);
    }
    eprintln!("condvar_wait: PASS");
}

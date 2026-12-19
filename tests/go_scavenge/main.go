// go_scavenge_test: the Go runtime's raw madvise(MADV_DONTNEED) under smash.
//
// Go (cgo builds map their heap through libc mmap, so smash tracks it) frees
// heap memory with raw madvise syscalls that smash's interposer never sees,
// and since Go 1.26 it treats a fully scavenged span as already zero
// (runtime/mheap.go initSpan). If smash held such a page compressed, the zap
// was a no-op and the next access restored the old contents: a fresh
// make([]byte) was not zero.
//
// Fill large slices (held in a global and read back afterwards, so the GC
// cannot free them early), wait until smash has compressed them (RssAnon
// halves; up to 30 s), free them and force the scavenger
// (debug.FreeOSMemory), then allocate again: every byte must be 0. Against
// smash 8b7c7371 (uffd reclaim) 3 of 3 runs failed on the x86-64 test host:
// one with 1004 of 1024 fresh slices holding old bytes, two with the Go
// runtime itself crashing on stale pointers in unzeroed memory ("marked free
// object in span", "fatal error: fault").
package main

/*
#include <stdlib.h>
static int one(void) { return 1; }
// exit(3), not os.Exit: libc atexit handlers run (smash's SMASH_STATS line).
static void finish(int rc) { exit(rc); }
*/
import "C"

import (
	"fmt"
	"os"
	"runtime"
	"runtime/debug"
	"strings"
	"time"
)

const (
	n  = 1024
	sz = 64 << 10 // large objects: one span each
)

var keep [][]byte
var held [][]byte

func rssAnon() int {
	b, _ := os.ReadFile("/proc/self/status")
	for _, l := range strings.Split(string(b), "\n") {
		if strings.HasPrefix(l, "RssAnon:") {
			v := 0
			fmt.Sscanf(strings.TrimSpace(strings.TrimPrefix(l, "RssAnon:")), "%d", &v)
			return v
		}
	}
	return 0
}

func main() {
	_ = C.one() // a cgo binary: the runtime maps memory through libc
	held = make([][]byte, n)
	bufs := held
	for i := range bufs {
		b := make([]byte, sz)
		for j := range b {
			b[j] = 0xAB
		}
		bufs[i] = b
	}
	start := rssAnon() // cold: wait for smash to compress them
	for t := 0; t < 120 && rssAnon() > start/2; t++ {
		time.Sleep(250 * time.Millisecond)
	}
	sum := 0
	for _, b := range held {
		sum += int(b[len(b)-1])
	}
	if sum != 0xAB*n {
		fmt.Fprintf(os.Stderr, "FAIL: the filled slices read back wrong before the discard (sum %d)\n", sum)
		C.finish(1)
	}
	held, bufs = nil, nil
	runtime.GC()
	debug.FreeOSMemory() // free the spans and scavenge them (raw DONTNEED)
	bad := 0
	for i := 0; i < n; i++ {
		b := make([]byte, sz)
		for _, v := range b {
			if v != 0 {
				bad++
				break
			}
		}
		keep = append(keep, b)
	}
	if bad > 0 {
		fmt.Fprintf(os.Stderr, "FAIL: %d of %d fresh %d KiB slices are not zero (old contents after a raw discard)\n", bad, n, sz>>10)
		C.finish(1)
	}
	fmt.Fprintf(os.Stderr, "go_scavenge_test: PASSED (%d fresh slices zero)\n", n)
	C.finish(0)
}

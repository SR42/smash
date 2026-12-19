/-
  SmashRawRemap.lean — companion to SmashRawRemap.tla.

  A raw mremap (or munmap) of a tracked external uffd page smash may hold in
  custody, and the fix: UFFD_FEATURE_EVENT_REMAP / _UNMAP on ext_uffd_. The
  kernel step moves (or unmaps) the VMA, raises mmap_changing and queues the
  event; mmap_changing stays up until the reader read()s it. The reader holds
  the gate exclusive and the tracking lock from read() to the end of
  processing (the re-key: the page's index -> its new address, or none).
  Every ext effect computes its address from the index inside a shared
  section; the ext ioctl in that section fails EAGAIN while mmap_changing is
  up (kernel 6.10+: the ioctl and the mmap_changing check are atomic against
  the remap). A section is two steps here (enter: take the address; effect:
  the ioctl), so the kernel step can fall between them.

  Covered: the page at A; one kernel step (mremap A -> B, or munmap A); a
  mapping appearing at A afterwards, raw or through the libc wrapper (whose
  registerRange first waits for mmap_changing = 0, then takes the tracking
  lock); the app (stores, the tracked restore: COPY; the MISSING
  zero-fills, tracked and stray); the compressor (snapshot through
  process_vm_readv: unmapped -> EFAULT -> skip, a foreign page is read;
  shadow discard; the MOVE out in two hops, page -> ext twin on ext_uffd_
  (EAGAIN-able; its src may be any anonymous VMA), twin -> scratch on uffd_
  (may fail: the frame stays in the twin and goes back through the MOVE-back
  path); the reclaim verify (commit only if the scratch equals the blob),
  the gated MOVE back with EAGAIN retry; no address -> drop the frame).
  Not covered here (TLA+ only): raw DONTNEED (SmashRawDiscard's proof; the
  combination is dontneed_fixed / all_fixed), the memcpy snapshot, deadlock
  freedom.

  Values are abstracted to tags: c (the current value), o (overwritten), f
  (the foreign mapping's contents), z (a zero-fill: never correct here, as
  there is no discard).

  `reachable_safe`: in every reachable state of the fixed protocol no MOVE
  takes a foreign frame, no MOVE back aborts, registerRange never reuses a
  stale index of a page in custody, the page (while mapped) holds the
  current value when present, and when MISSING it is COMPRESSED (blob = the
  current value) or being reclaimed (scratch = the current value).
  Witnesses: `scratchmove_theft` (MOVE out on the scratch ctx steals the
  foreign frame at the stale address), `noregwait_stale` (the wrapper
  registers before the reader re-keys), `twinabort_abort` (the twin-back
  in hop 1's section gets EAGAIN).
-/
namespace SmashRawRemap

inductive Loc | a | b | gone
  deriving DecidableEq, Repr
inductive Tag | c | o | f | z
  deriving DecidableEq, Repr
inductive St | active | shadow | compressed | inflight
  deriving DecidableEq, Repr
/-- the kernel step: not yet; event queued; read by the reader; mremap/munmap returned -/
inductive Ph | idle | queued | released | done
  deriving DecidableEq, Repr
/-- the libc wrapper's registration of the mapping at A -/
inductive W | none | mapped | done
  deriving DecidableEq, Repr
/-- the compressor (page lock held outside idle / dead) -/
inductive C | idle | snap (x : Loc) | move (x : Loc) | hop2 (x : Loc) | post | back (x : Loc) | dead
  deriving DecidableEq, Repr
/-- the app's tracked restore (page lock held, in a section) -/
inductive A | idle | copy (x : Loc) | zf (x : Loc)
  deriving DecidableEq, Repr
/-- the app's stray zero-fill (no page lock, in a section) -/
inductive Sy | none | at (x : Loc)
  deriving DecidableEq, Repr
inductive Variant | fixed | scratchmove | noregwait | twinabort
  deriving DecidableEq, Repr

-- Exhaustive matches throughout: a wildcard arm elaborates through
-- Classical.choice.
/-- the MOVE out goes through ext_uffd_ (EAGAIN while mmap_changing) -/
def Variant.ext : Variant → Bool
  | .fixed => true | .scratchmove => false | .noregwait => true | .twinabort => true
/-- registerRange waits for mmap_changing = 0 -/
def Variant.regWait : Variant → Bool
  | .fixed => true | .scratchmove => true | .noregwait => false | .twinabort => true
/-- a failed hop 2 leaves the section and takes the gated MOVE-back path -/
def Variant.twinRetry : Variant → Bool
  | .fixed => true | .scratchmove => true | .noregwait => true | .twinabort => false

def C.sec : C → Bool
  | .idle => false | .snap _ => true | .move _ => true | .hop2 _ => true
  | .post => false | .back _ => true | .dead => false
def A.sec : A → Bool
  | .idle => false | .copy _ => true | .zf _ => true
def Sy.sec : Sy → Bool
  | .none => false | .at _ => true
/-- the reclaim holds the frame (st = inflight) -/
def C.out : C → Bool
  | .idle => false | .snap _ => false | .move _ => false | .hop2 _ => true
  | .post => true | .back _ => true | .dead => false

structure S where
  kaddr : Loc      -- where the page is
  addr : Loc       -- smash's index -> address
  ph : Ph
  rproc : Bool     -- the reader between read() and the end of processing
  foreign : Bool   -- a mapping at A after the kernel step
  wph : W
  st : St
  present : Bool
  frame : Tag
  blob : Tag
  scratch : Tag    -- the twin or the scratch
  twin : Bool      -- hop 2 failed: the frame is in the twin
  cpc : C
  app : A
  stray : Sy
  theft : Bool
  aborted : Bool
  staleReg : Bool

def init : S :=
  { kaddr := .a, addr := .a, ph := .idle, rproc := false, foreign := false, wph := .none,
    st := .active, present := true, frame := .c, blob := .c, scratch := .c, twin := false,
    cpc := .idle, app := .idle, stray := .none, theft := false, aborted := false,
    staleReg := false }

/-- mmap_changing > 0 -/
def busy (s : S) : Bool :=
  match s.ph with | .idle => false | .queued => true | .released => true | .done => false
def custody (s : S) : Bool :=
  match s.st with | .active => false | .shadow => true | .compressed => true | .inflight => true
def sec (s : S) : Bool := s.cpc.sec || s.app.sec || s.stray.sec
/-- a store retags the old current value -/
def ro : Tag → Tag | .c => .o | .o => .o | .f => .f | .z => .z

inductive Step (v : Variant) : S → S → Prop where
  -- the kernel
  | mremap (s : S) : s.ph = .idle → Step v s { s with kaddr := .b, ph := .queued }
  | munmap (s : S) : s.ph = .idle → Step v s { s with kaddr := .gone, ph := .queued }
  | wake (s : S) : s.ph = .released → Step v s { s with ph := .done }
  | fmapRaw (s : S) : s.kaddr ≠ .a → s.foreign = false → s.wph = .none →
      Step v s { s with foreign := true, wph := .done }
  | fmapLibc (s : S) : s.kaddr ≠ .a → s.foreign = false → s.wph = .none →
      Step v s { s with foreign := true, wph := .mapped }
  -- the reader
  | read (s : S) : s.ph = .queued → sec s = false →
      Step v s { s with ph := .released, rproc := true }
  | proc (s : S) : s.rproc = true → Step v s { s with addr := s.kaddr, rproc := false }
  -- the libc wrapper's registerRange (tracking lock: not while the reader processes)
  | wregStale (s : S) : s.wph = .mapped → s.rproc = false → (v.regWait = true → busy s = false) →
      s.addr = .a → s.kaddr ≠ .a →
      Step v s { s with wph := .done, staleReg := s.staleReg || custody s, st := .active }
  | wregOk (s : S) : s.wph = .mapped → s.rproc = false → (v.regWait = true → busy s = false) →
      ¬(s.addr = .a ∧ s.kaddr ≠ .a) → Step v s { s with wph := .done }
  -- the app
  | store (s : S) : s.kaddr ≠ .gone → s.present = true →
      Step v s { s with frame := .c, blob := ro s.blob, scratch := ro s.scratch }
  | copyEnter (s : S) : s.app = .idle → s.cpc = .idle → s.rproc = false → s.kaddr ≠ .gone →
      s.present = false → s.st = .compressed → Step v s { s with app := .copy s.addr }
  | zfEnter (s : S) : s.app = .idle → s.cpc = .idle → s.rproc = false → s.kaddr ≠ .gone →
      s.present = false → (s.st = .active ∨ s.st = .shadow) → Step v s { s with app := .zf s.addr }
  | copyOk (s : S) (x : Loc) : s.app = .copy x → busy s = false → x = s.kaddr → s.kaddr ≠ .gone →
      s.present = false →
      Step v s { s with present := true, frame := s.blob, st := .active, app := .idle }
  | copyNot (s : S) (x : Loc) : s.app = .copy x →
      ¬(busy s = false ∧ x = s.kaddr ∧ s.kaddr ≠ .gone ∧ s.present = false) →
      Step v s { s with app := .idle }
  | zfOk (s : S) (x : Loc) : s.app = .zf x → busy s = false → x = s.kaddr → s.kaddr ≠ .gone →
      s.present = false →
      Step v s { s with present := true, frame := .z, st := .active, app := .idle }
  | zfNot (s : S) (x : Loc) : s.app = .zf x →
      ¬(busy s = false ∧ x = s.kaddr ∧ s.kaddr ≠ .gone ∧ s.present = false) →
      Step v s { s with app := .idle }
  /-- a MISSING fault at an address smash does not track: re-checked in a section -/
  | strayEnter (s : S) : s.stray = .none → s.rproc = false → s.kaddr ≠ .gone →
      s.present = false → s.addr ≠ s.kaddr → Step v s { s with stray := .at s.kaddr }
  | strayZero (s : S) (x : Loc) : s.stray = .at x → busy s = false → x = s.kaddr →
      s.present = false → Step v s { s with present := true, frame := .z, stray := .none }
  | strayNot (s : S) (x : Loc) : s.stray = .at x →
      ¬(busy s = false ∧ x = s.kaddr ∧ s.present = false) → Step v s { s with stray := .none }
  -- the compressor
  | snapEnter (s : S) : s.cpc = .idle → s.app = .idle → s.rproc = false → s.st = .active →
      Step v s { s with cpc := .snap s.addr }
  | snapOk (s : S) (x : Loc) : s.cpc = .snap x → x = s.kaddr → s.kaddr ≠ .gone → s.present = true →
      Step v s { s with st := .shadow, blob := s.frame, cpc := .idle }
  | snapForeign (s : S) (x : Loc) : s.cpc = .snap x → x = .a → s.kaddr ≠ .a → s.foreign = true →
      Step v s { s with st := .shadow, blob := .f, cpc := .idle }
  | snapSkip (s : S) (x : Loc) : s.cpc = .snap x →
      ¬(x = s.kaddr ∧ s.kaddr ≠ .gone ∧ s.present = true) →
      ¬(x = .a ∧ s.kaddr ≠ .a ∧ s.foreign = true) → Step v s { s with cpc := .idle }
  | sdrop (s : S) : s.cpc = .idle → s.app = .idle → s.st = .shadow →
      Step v s { s with st := .active }
  | moveEnter (s : S) : s.cpc = .idle → s.app = .idle → s.rproc = false → s.st = .shadow →
      Step v s { s with cpc := .move s.addr }
  /-- EAGAIN: leave the section, keep the snapshot -/
  | moveAgain (s : S) (x : Loc) : s.cpc = .move x → v.ext = true → busy s = true →
      Step v s { s with cpc := .idle }
  | moveOk (s : S) (x : Loc) : s.cpc = .move x → (v.ext = true → busy s = false) →
      x = s.kaddr → s.kaddr ≠ .gone → s.present = true →
      Step v s { s with scratch := s.frame, present := false, st := .inflight,
                        cpc := if v.ext then .hop2 x else .post }
  | moveTheft (s : S) (x : Loc) : s.cpc = .move x → (v.ext = true → busy s = false) →
      x = .a → s.kaddr ≠ .a → s.foreign = true →
      Step v s { s with theft := true, scratch := .f, st := .inflight, cpc := .post }
  | moveRefused (s : S) (x : Loc) : s.cpc = .move x → (v.ext = true → busy s = false) →
      ¬(x = s.kaddr ∧ s.kaddr ≠ .gone ∧ s.present = true) →
      ¬(x = .a ∧ s.kaddr ≠ .a ∧ s.foreign = true) →
      Step v s { s with st := .active, cpc := .idle }
  | hop2Ok (s : S) (x : Loc) : s.cpc = .hop2 x → Step v s { s with cpc := .post }
  | hop2Fail (s : S) (x : Loc) : s.cpc = .hop2 x → v.twinRetry = true →
      Step v s { s with cpc := .post, twin := true }
  /-- as first implemented: the twin-back in hop 1's section -/
  | hop2Back (s : S) (x : Loc) : s.cpc = .hop2 x → v.twinRetry = false → busy s = false →
      x = s.kaddr → s.kaddr ≠ .gone →
      Step v s { s with present := true, frame := s.scratch, st := .active, cpc := .idle }
  | hop2Abort (s : S) (x : Loc) : s.cpc = .hop2 x → v.twinRetry = false →
      ¬(busy s = false ∧ x = s.kaddr ∧ s.kaddr ≠ .gone) →
      Step v s { s with aborted := true, cpc := .dead }
  /-- post-MOVE, gated: no address -> drop; verify -> commit; else MOVE back -/
  | postDrop (s : S) : s.cpc = .post → s.rproc = false → s.addr = .gone →
      Step v s { s with st := .active, cpc := .idle, twin := false }
  | postCommit (s : S) : s.cpc = .post → s.rproc = false → s.addr ≠ .gone → s.twin = false →
      s.scratch = s.blob → Step v s { s with st := .compressed, cpc := .idle }
  | postBack (s : S) : s.cpc = .post → s.rproc = false → s.addr ≠ .gone →
      (s.twin = true ∨ s.scratch ≠ s.blob) → Step v s { s with cpc := .back s.addr }
  | backAgain (s : S) (x : Loc) : s.cpc = .back x → busy s = true → Step v s { s with cpc := .post }
  | backOk (s : S) (x : Loc) : s.cpc = .back x → busy s = false → x = s.kaddr → s.kaddr ≠ .gone →
      Step v s { s with present := true, frame := s.scratch, st := .active, cpc := .idle,
                        twin := false }
  | backAbort (s : S) (x : Loc) : s.cpc = .back x → busy s = false →
      ¬(x = s.kaddr ∧ s.kaddr ≠ .gone) → Step v s { s with aborted := true, cpc := .dead }

inductive Reachable (v : Variant) : S → Prop where
  | init : Reachable v init
  | step {s t : S} : Reachable v s → Step v s t → Reachable v t

def Safe (s : S) : Prop :=
  s.theft = false ∧ s.aborted = false ∧ s.staleReg = false ∧
  (s.kaddr ≠ .gone → s.present = true → s.frame = .c) ∧
  (s.kaddr ≠ .gone → s.present = false →
     (s.st = .compressed ∧ s.blob = .c) ∨ (s.st = .inflight ∧ s.scratch = .c))

/-- One field per location instead of `∀ x`: simp rewriting under a binder
    goes through funext (Quot.sound). -/
structure Inv (s : S) : Prop where
  a1 : s.ph = .idle → s.kaddr = .a ∧ s.addr = .a ∧ s.rproc = false
  a2 : s.ph = .queued → s.rproc = false
  a3 : s.addr ≠ s.kaddr → s.ph = .queued ∨ s.rproc = true
  a4 : s.addr = .a ∨ s.addr = s.kaddr
  a5 : s.rproc = true → sec s = false
  mv_a : s.cpc = .move .a → Loc.a = s.kaddr ∨ s.ph = .queued
  mv_b : s.cpc = .move .b → Loc.b = s.kaddr ∨ s.ph = .queued
  mv_gone : s.cpc = .move .gone → Loc.gone = s.kaddr ∨ s.ph = .queued
  bk_a : s.cpc = .back .a → Loc.a ≠ .gone ∧ (Loc.a = s.kaddr ∨ s.ph = .queued)
  bk_b : s.cpc = .back .b → Loc.b ≠ .gone ∧ (Loc.b = s.kaddr ∨ s.ph = .queued)
  bk_gone : s.cpc = .back .gone → Loc.gone ≠ .gone ∧ (Loc.gone = s.kaddr ∨ s.ph = .queued)
  sy_a : s.stray = .at .a → s.ph = .queued
  sy_b : s.stray = .at .b → s.ph = .queued
  sy_gone : s.stray = .at .gone → s.ph = .queued
  d1 : s.present = true → s.frame = .c
  d2 : s.st = .compressed → s.present = false ∧ s.blob = .c
  d3 : s.st = .inflight → s.present = false ∧ s.scratch = .c
  d4 : s.cpc.out = true → s.st = .inflight
  d5 : s.kaddr ≠ .gone → s.present = false → s.st = .compressed ∨ s.st = .inflight
  d7_a : s.app = .copy .a → s.st = .compressed ∧ s.cpc = .idle
  d7_b : s.app = .copy .b → s.st = .compressed ∧ s.cpc = .idle
  d7_gone : s.app = .copy .gone → s.st = .compressed ∧ s.cpc = .idle
  d8_a : s.app ≠ .zf .a
  d8_b : s.app ≠ .zf .b
  d8_gone : s.app ≠ .zf .gone
  ds_a : s.cpc = .snap .a → s.st = .active
  ds_b : s.cpc = .snap .b → s.st = .active
  ds_gone : s.cpc = .snap .gone → s.st = .active
  dm_a : s.cpc = .move .a → s.st = .shadow
  dm_b : s.cpc = .move .b → s.st = .shadow
  dm_gone : s.cpc = .move .gone → s.st = .shadow
  sf : s.theft = false ∧ s.aborted = false ∧ s.staleReg = false ∧ s.cpc ≠ .dead

theorem Inv.mv {s : S} (hi : Inv s) (x : Loc) (h : s.cpc = .move x) :
    x = s.kaddr ∨ s.ph = .queued := by
  cases x
  · exact hi.mv_a h
  · exact hi.mv_b h
  · exact hi.mv_gone h
theorem Inv.bk {s : S} (hi : Inv s) (x : Loc) (h : s.cpc = .back x) :
    x ≠ .gone ∧ (x = s.kaddr ∨ s.ph = .queued) := by
  cases x
  · exact hi.bk_a h
  · exact hi.bk_b h
  · exact hi.bk_gone h

theorem Inv.d7 {s : S} (hi : Inv s) (x : Loc) (h : s.app = .copy x) :
    s.st = .compressed ∧ s.cpc = .idle := by
  cases x
  · exact hi.d7_a h
  · exact hi.d7_b h
  · exact hi.d7_gone h
theorem Inv.d8 {s : S} (hi : Inv s) (x : Loc) : s.app ≠ .zf x := by
  cases x
  · exact hi.d8_a
  · exact hi.d8_b
  · exact hi.d8_gone
theorem Inv.sy {s : S} (hi : Inv s) (x : Loc) (h : s.stray = .at x) : s.ph = .queued := by
  cases x
  · exact hi.sy_a h
  · exact hi.sy_b h
  · exact hi.sy_gone h
theorem Inv.dm {s : S} (hi : Inv s) (x : Loc) (h : s.cpc = .move x) : s.st = .shadow := by
  cases x
  · exact hi.dm_a h
  · exact hi.dm_b h
  · exact hi.dm_gone h

theorem inv_init : Inv init := by
  constructor <;> simp [init, sec, C.sec, A.sec, Sy.sec, C.out]

macro "easy" : tactic => `(tactic|
  first
  | assumption
  | (intros; simp_all [sec, busy, custody, ro, C.sec, A.sec, Sy.sec, C.out,
                        Variant.ext, Variant.regWait, Variant.twinRetry]))

set_option maxHeartbeats 8000000 in
theorem inv_step {s t : S} (hi : Inv s) (hs : Step .fixed s t) : Inv t := by
  have mv := hi.mv
  have bk := hi.bk
  have hi0 := hi
  obtain ⟨a1, a2, a3, a4, a5, mv_a, mv_b, mv_gone, bk_a, bk_b, bk_gone, sy_a, sy_b, sy_gone, d1, d2, d3, d4, d5, d7_a, d7_b, d7_gone, d8_a, d8_b, d8_gone, ds_a, ds_b, ds_gone, dm_a, dm_b, dm_gone, sf⟩ := hi
  -- a fresh address in a section: the index is current, or the event is queued
  have fresh : s.rproc = false → s.addr = s.kaddr ∨ s.ph = .queued := by
    intro hr
    by_cases h : s.addr = s.kaddr
    · exact Or.inl h
    · rcases a3 h with h' | h'
      · exact Or.inr h'
      · simp [h'] at hr
  cases hs
  case wregStale h1 h2 h3 h4 h5 =>
    exfalso
    rcases fresh h2 with h | h
    · exact h5 (h4 ▸ h).symm
    · have := h3 rfl; simp [busy, h] at this
  case moveTheft x h1 h2 h3 h4 h5 =>
    exfalso
    rcases mv x h1 with h | h
    · exact h4 (h3 ▸ h).symm
    · have := h2 rfl; simp [busy, h] at this
  case backAbort x h1 h2 h3 =>
    exfalso
    obtain ⟨hg, h | h⟩ := bk x h1
    · exact h3 ⟨h, h ▸ hg⟩
    · simp [busy, h] at h2
  case zfEnter h1 h2 h3 h4 h5 h6 =>
    exfalso
    rcases d5 h4 h5 with h | h <;> rcases h6 with h' | h' <;> simp_all
  case zfOk x h1 _ _ _ _ =>
    exact absurd h1 (hi0.d8 x)
  case strayZero x h1 h2 _ _ =>
    have := hi0.sy x h1; simp [busy, this] at h2
  case copyOk x h1 h2 h3 h4 h5 =>
    have hd := hi0.d7 x h1
    clear mv bk hi0
    constructor <;> easy
  case moveRefused x h1 h2 h3 h4 =>
    have hd := hi0.dm x h1
    clear mv bk hi0
    constructor <;> easy
  case moveEnter h1 h2 h3 h4 =>
    have hk := fresh h3
    clear mv bk hi0
    constructor <;> easy
  case postBack h1 h2 h3 h4 =>
    have hk := fresh h2
    clear mv bk hi0
    constructor <;> easy
  all_goals clear mv bk hi0
  all_goals constructor <;> easy

theorem reachable_inv {s : S} (h : Reachable .fixed s) : Inv s := by
  induction h with
  | init => exact inv_init
  | step _ hs ih => exact inv_step ih hs

theorem reachable_safe {s : S} (h : Reachable .fixed s) : Safe s := by
  have hi := reachable_inv h
  obtain ⟨t, ab, sr, _⟩ := hi.sf
  have d1 := hi.d1; have d2 := hi.d2; have d3 := hi.d3; have d5 := hi.d5
  refine ⟨t, ab, sr, fun _ hp => d1 hp, fun hk hp => ?_⟩
  rcases d5 hk hp with hc | hc
  · exact Or.inl ⟨hc, (d2 hc).2⟩
  · exact Or.inr ⟨hc, (d3 hc).2⟩

/-- scratchmove: the MOVE out on the scratch ctx (no EAGAIN) at the stale A
    takes the frame of the mapping that appeared there. -/
theorem scratchmove_theft : ∃ s, Reachable .scratchmove s ∧ s.theft = true :=
  ⟨_, .step (.step (.step (.step (.step (.step .init
        (Step.mremap _ (by decide)))
        (Step.fmapRaw _ (by decide) (by decide) (by decide)))
        (Step.snapEnter _ (by decide) (by decide) (by decide) (by decide)))
        (Step.snapForeign _ .a (by decide) (by decide) (by decide) (by decide)))
        (Step.moveEnter _ (by decide) (by decide) (by decide) (by decide)))
        (Step.moveTheft _ .a (by decide) (by decide) (by decide) (by decide) (by decide)),
   rfl⟩

/-- noregwait: a mapping at A registers before the reader re-keys; the
    stale index of a SHADOW page is reused and set ACTIVE. -/
theorem noregwait_stale : ∃ s, Reachable .noregwait s ∧ s.staleReg = true :=
  ⟨_, .step (.step (.step (.step (.step .init
        (Step.snapEnter _ (by decide) (by decide) (by decide) (by decide)))
        (Step.snapOk _ .a (by decide) (by decide) (by decide) (by decide)))
        (Step.mremap _ (by decide)))
        (Step.fmapLibc _ (by decide) (by decide) (by decide)))
        (Step.wregStale _ (by decide) (by decide) (by decide) (by decide) (by decide)),
   rfl⟩

/-- twinabort: hop 2 fails after a remap; the twin-back in hop 1's section
    gets EAGAIN and smash abort()s. -/
theorem twinabort_abort : ∃ s, Reachable .twinabort s ∧ s.aborted = true :=
  ⟨_, .step (.step (.step (.step (.step (.step .init
        (Step.snapEnter _ (by decide) (by decide) (by decide) (by decide)))
        (Step.snapOk _ .a (by decide) (by decide) (by decide) (by decide)))
        (Step.moveEnter _ (by decide) (by decide) (by decide) (by decide)))
        (Step.moveOk _ .a (by decide) (by decide) (by decide) (by decide) (by decide)))
        (Step.mremap _ (by decide)))
        (Step.hop2Abort _ .a (by decide) (by decide) (by decide)),
   rfl⟩

end SmashRawRemap

#print axioms SmashRawRemap.reachable_safe
#print axioms SmashRawRemap.scratchmove_theft
#print axioms SmashRawRemap.noregwait_stale
#print axioms SmashRawRemap.twinabort_abort

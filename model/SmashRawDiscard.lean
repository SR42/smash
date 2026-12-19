/-
  SmashRawDiscard.lean — companion to SmashRawDiscard.tla.

  A raw madvise(MADV_DONTNEED) of an external uffd page smash may hold in
  custody (a blob, or a reclaim in flight), and the UFFD_EVENT_REMOVE
  protocol: the reader flags the page (zpend_ always, removed_ if smash has
  custody) inside the gate's exclusive section; every smash effect runs in a
  shared section with its flag check, so here each is one atomic step.

  Values are abstracted to their class in the spec (`Tag`):
    z  zero
    c  the current value (the last store; nonzero)
    o  a nonzero value stored before a discard began, no longer current
    n  a nonzero value stored after the last discard began, overwritten
  A load may return c, or z while zero is allowed (a discard in flight or
  returned with no store since, `zok`). Tags are retagged when the spec's
  current value moves: a store (c becomes o or n), a discard's begin (n
  becomes o: every value so far is older than it) and its return (if no
  store happened since its begin, c becomes o and the current value is 0).

  One page; one discard in flight at a time, any number of them in
  sequence; any number of stores, compress cycles (snapshot, shadow
  discard, MOVE, commit / MOVE back / drop), restores (fault, prefetch),
  reader settles and libc detaches, in any interleaving. No EAGAIN: an ioctl
  never fails, so the result holds whether or not mmap_changing blocks
  smash's ioctls (the TLA+ model has both, overlapping discards, the
  two-step gate sections and the deadlock checks).

  `reachable_safe`: in every reachable state of the fixed protocol a load of
  the page returns the current value, or zero while zero is allowed (no
  stale read, no lost write). Inductive invariant `Inv`.
  Witnesses (concrete traces to a load of an `o` value):
  `nofix_stale` (master: no events), `nozpend_stale` (W2: the reader sees
  an ACTIVE page, the compressor MOVEs it out before the zap),
  `nopostmove_stale` (post-MOVE ignores removed_: the pre-discard frame is
  MOVEd back after the zap).
-/
namespace SmashRawDiscard

inductive Tag | z | c | o | n
  deriving DecidableEq, Repr
inductive St | active | shadow | compressed | inflight
  deriving DecidableEq, Repr
/-- the discard: idle; queued (a: event queued, blocked); released (b: the
    reader read it); woke (c); zapped (d); then return (e) -> idle -/
inductive Ph | idle | queued | released | woke | zapped
  deriving DecidableEq, Repr
inductive Variant | fixed | nofix | nozpend | nopostmove
  deriving DecidableEq, Repr

-- Exhaustive matches throughout: a wildcard arm elaborates through
-- Classical.choice.
def Variant.events : Variant → Bool
  | .fixed => true | .nofix => false | .nozpend => true | .nopostmove => true
def Variant.zp : Variant → Bool
  | .fixed => true | .nofix => false | .nozpend => false | .nopostmove => true
def Variant.post : Variant → Bool
  | .fixed => true | .nofix => true | .nozpend => true | .nopostmove => false

structure S where
  st : St
  present : Bool
  frame : Tag
  blob : Tag
  scratch : Tag
  removed : Bool
  zpend : Bool
  ph : Ph
  curNone : Bool   -- the current value is 0
  curOld : Bool    -- the current value was stored before the discard in flight began
  zeroOK : Bool    -- 0 is allowed (a discard in flight, or one that may linearize after the last store)

def init : S :=
  { st := .active, present := true, frame := .z, blob := .z, scratch := .z,
    removed := false, zpend := false, ph := .idle, curNone := true, curOld := false,
    zeroOK := false }

def rStore (old : Bool) : Tag → Tag
  | .z => .z | .c => if old then .o else .n | .o => .o | .n => .n
def rBegin : Tag → Tag
  | .z => .z | .c => .c | .o => .o | .n => .o
def rRet (old : Bool) : Tag → Tag
  | .z => .z | .c => if old then .o else .c | .o => .o | .n => .n

def custody (s : S) : Bool :=
  s.st = .shadow || s.st = .compressed || s.st = .inflight

inductive Step (v : Variant) : S → S → Prop where
  -- kernel
  | begin (s : S) : s.ph = .idle →
      Step v s { s with ph := if v.events then .queued else .woke,
                        frame := rBegin s.frame, blob := rBegin s.blob,
                        scratch := rBegin s.scratch, curOld := !s.curNone, zeroOK := true }
  /-- the reader, gate exclusive: read() releases the madvise; flags -/
  | read (s : S) : s.ph = .queued →
      Step v s { s with ph := .released, removed := s.removed || custody s, zpend := true }
  | wake (s : S) : s.ph = .released → Step v s { s with ph := .woke }
  | zap (s : S) : s.ph = .woke → Step v s { s with ph := .zapped, present := false }
  | ret (s : S) : s.ph = .zapped →
      Step v s { s with ph := .idle, frame := rRet s.curOld s.frame,
                        blob := rRet s.curOld s.blob, scratch := rRet s.curOld s.scratch,
                        curNone := s.curNone || s.curOld, curOld := false }
  -- app
  | store (s : S) : s.present = true →
      Step v s { s with frame := .c, blob := rStore s.curOld s.blob,
                        scratch := rStore s.curOld s.scratch, curOld := false,
                        curNone := false, zeroOK := decide (s.ph ≠ .idle) }
  -- restores (fault, prefetch, drain): COPY, or zero instead
  | copy (s : S) : s.st = .compressed → s.present = false → s.removed = false →
      Step v s { s with st := .active, present := true, frame := s.blob }
  | zeroc (s : S) : s.st = .compressed → s.removed = true →
      Step v s { s with st := .active, removed := false }
  /-- missing fault on an ACTIVE or SHADOW page (or the libc refill): ZEROPAGE -/
  | zf (s : S) : s.present = false → (s.st = .active ∨ s.st = .shadow) →
      Step v s { s with st := .active, present := true, frame := .z, removed := false,
                        zpend := false }
  -- compressor
  | snap (s : S) : s.st = .active → (v.zp = false ∨ s.zpend = false) →
      Step v s { s with st := .shadow, present := true,
                        frame := if s.present then s.frame else .z,
                        blob := if s.present then s.frame else .z }
  /-- zpend_ set and mincore() == 0: the observation clears it -/
  | snapz (s : S) : v.zp = true → s.st = .active → s.zpend = true → s.present = false →
      Step v s { s with st := .shadow, present := true, frame := .z, blob := .z, zpend := false }
  /-- shadow discarded (write tracking, budget): custody exit -/
  | sdrop (s : S) : s.st = .shadow →
      Step v s { s with st := .active, removed := false,
                        zpend := s.zpend || (s.removed && s.present) }
  | move (s : S) : s.st = .shadow → (v.zp = false ∨ s.zpend = false) → s.present = true →
      Step v s { s with st := .inflight, scratch := s.frame, present := false }
  /-- MOVE refused (the zap came first, ENOENT): custody exit -/
  | refused (s : S) : s.st = .shadow → (v.zp = false ∨ s.zpend = false) → s.present = false →
      Step v s { s with st := .active, removed := false }
  | pdrop (s : S) : v.post = true → s.st = .inflight → s.removed = true →
      Step v s { s with st := .active, removed := false }
  | commit (s : S) : s.st = .inflight → (v.post = false ∨ s.removed = false) →
      s.scratch = s.blob → Step v s { s with st := .compressed, blob := s.scratch }
  | back (s : S) : s.st = .inflight → (v.post = false ∨ s.removed = false) →
      Step v s { s with st := .active, present := true, frame := s.scratch }
  -- reader settle of a flagged SHADOW: MOVE the frame out and drop it
  | rsdrop (s : S) : s.st = .shadow → s.removed = true →
      Step v s { s with st := .active, present := false, removed := false }
  /-- libc interposer, kPurge detach (its discard has begun) -/
  | detach (s : S) : s.ph = .queued → (s.st = .shadow ∨ s.st = .compressed) →
      Step v s { s with st := .active, removed := false,
                        zpend := s.zpend || (s.removed && s.present) }

inductive Reachable (v : Variant) : S → Prop where
  | init : Reachable v init
  | step {s t : S} : Reachable v s → Step v s t → Reachable v t

/-- zero is allowed now -/
def zok (s : S) : Bool := s.zeroOK || s.curNone
/-- a value a load may return now -/
def Good (s : S) (t : Tag) : Prop := t = .c ∨ (t = .z ∧ zok s = true)
/-- after the read, before the return -/
def Post (p : Ph) : Prop := p = .released ∨ p = .woke ∨ p = .zapped

structure Inv (s : S) : Prop where
  p0 : s.st = .compressed ∨ s.st = .inflight → s.present = false
  c0 : s.curNone = true → s.frame ≠ .c ∧ s.blob ≠ .c ∧ s.scratch ≠ .c
  z1 : s.ph ≠ .idle → s.zeroOK = true
  r1 : s.removed = true → s.zeroOK = true
  r2 : s.removed = true → s.st ≠ .active
  r3 : s.removed = true → s.zpend = true
  rn : s.removed = true → s.present = true → s.ph = .released ∨ s.ph = .woke
  m  : s.present = false → (s.st = .active ∨ s.st = .shadow) → zok s = true
  gf : s.present = true → Good s s.frame
  gb : s.st = .compressed → s.removed = false → Good s s.blob
  gs : s.st = .inflight → s.removed = false → Good s s.scratch
  k  : (s.ph = .released ∨ s.ph = .woke) → s.present = true → s.frame = .c →
       s.curOld = true → s.zpend = true
  l  : s.ph = .zapped → s.present = true → s.frame = .c → s.curOld = false
  j1 : Post s.ph → s.st = .compressed → s.removed = false → s.blob = .c → s.curOld = false
  j2 : Post s.ph → s.st = .inflight → s.removed = false → s.scratch = .c → s.curOld = false

theorem inv_init : Inv init := by
  refine ⟨?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_⟩ <;>
    intros <;> simp_all [init, Good, zok, Post]

@[simp] theorem rStore_c (b : Bool) (t : Tag) : rStore b t = .c ↔ False := by
  cases t <;> cases b <;> simp [rStore]
@[simp] theorem rStore_z (b : Bool) (t : Tag) : rStore b t = .z ↔ t = .z := by
  cases t <;> cases b <;> simp [rStore]
@[simp] theorem rBegin_c (t : Tag) : rBegin t = .c ↔ t = .c := by cases t <;> simp [rBegin]
@[simp] theorem rBegin_z (t : Tag) : rBegin t = .z ↔ t = .z := by cases t <;> simp [rBegin]
@[simp] theorem rRet_false (t : Tag) : rRet false t = t := by cases t <;> rfl
@[simp] theorem rRet_true_c (t : Tag) : rRet true t = .c ↔ False := by cases t <;> simp [rRet]
@[simp] theorem rRet_z (b : Bool) (t : Tag) : rRet b t = .z ↔ t = .z := by
  cases t <;> cases b <;> simp [rRet]

macro "easy" : tactic => `(tactic|
  (intros; simp_all [Good, zok, Post, custody, Variant.zp, Variant.post, Variant.events]; done))

macro "crush" : tactic => `(tactic|
  (refine ⟨?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_⟩ <;> easy))

set_option maxHeartbeats 2000000 in
theorem inv_step {s t : S} (hi : Inv s) (hs : Step .fixed s t) : Inv t := by
  obtain ⟨p0, c0, z1, r1, r2, r3, rn, m, gf, gb, gs, k, l, j1, j2⟩ := hi
  cases hs with
  | begin h =>
    refine ⟨?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_⟩
    any_goals easy
    · intro hp; unfold Good; rcases gf hp with h1 | ⟨h1, _⟩
      · exact Or.inl (by simp [h1])
      · exact Or.inr ⟨by simp [h1], by simp [zok]⟩
    · intro hc hr; unfold Good; rcases gb hc hr with h1 | ⟨h1, _⟩
      · exact Or.inl (by simp [h1])
      · exact Or.inr ⟨by simp [h1], by simp [zok]⟩
    · intro hc hr; unfold Good; rcases gs hc hr with h1 | ⟨h1, _⟩
      · exact Or.inl (by simp [h1])
      · exact Or.inr ⟨by simp [h1], by simp [zok]⟩
  | read h =>
    refine ⟨?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_⟩
    any_goals easy
    · intro hr hst
      dsimp only at hr hst
      have hc : custody s = false := by simp [custody, hst]
      simp only [hc, Bool.or_false] at hr
      exact r2 hr hst
  | wake h => crush
  | zap h => crush
  | ret h =>
    have hP : Post s.ph := Or.inr (Or.inr h)
    refine ⟨?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_⟩
    any_goals easy
    · intro hn; dsimp only at hn ⊢
      cases ho : s.curOld
      · simp only [ho, Bool.or_false, rRet_false] at hn ⊢; exact c0 hn
      · simp [rRet_true_c]
    · intro hp; dsimp only at hp; unfold Good; rcases gf hp with h1 | ⟨h1, hz⟩
      · have ho := l h hp h1; left; simp [ho, h1]
      · right; refine ⟨by simp [h1], ?_⟩
        have hz1 := z1 (by simp [h]); simp only [zok]; simp [hz1]
    · intro hc hr; dsimp only at hc hr; unfold Good; rcases gb hc hr with h1 | ⟨h1, hz⟩
      · have ho := j1 hP hc hr h1; left; simp [ho, h1]
      · right; refine ⟨by simp [h1], ?_⟩
        have hz1 := z1 (by simp [h]); simp only [zok]; simp [hz1]
    · intro hc hr; dsimp only at hc hr; unfold Good; rcases gs hc hr with h1 | ⟨h1, hz⟩
      · have ho := j2 hP hc hr h1; left; simp [ho, h1]
      · right; refine ⟨by simp [h1], ?_⟩
        have hz1 := z1 (by simp [h]); simp only [zok]; simp [hz1]
  | store hp =>
    refine ⟨?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_⟩
    any_goals easy
    · intro hr; rcases rn hr hp with h1 | h1 <;> simp [h1]
  | copy hc hp hr => crush
  | zeroc hc hr => crush
  | zf hp hst => crush
  | snap hst hz =>
    refine ⟨?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_⟩
    any_goals easy
    · intro _; cases hp : s.present
      · have := m hp (Or.inl hst); unfold Good; simp_all [zok]
      · exact gf hp
    · intro h1 _ hf; cases hp : s.present
      · simp [hp] at hf
      · simp only [hp] at hf; exact l h1 hp hf
  | snapz _ hst hz hp =>
    have hr : s.removed = false := by
      cases h : s.removed
      · rfl
      · exact absurd hst (r2 h)
    refine ⟨?_, ?_, z1, r1, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_⟩
    · intro h; rcases h with h | h <;> cases h
    · intro hn; obtain ⟨_, _, c⟩ := c0 hn; exact ⟨(fun h => nomatch h), (fun h => nomatch h), c⟩
    · intro h; dsimp only at h; rw [hr] at h; cases h
    · intro h; dsimp only at h; rw [hr] at h; cases h
    · intro h; dsimp only at h; rw [hr] at h; cases h
    · intro h; cases h
    · intro _; exact Or.inr ⟨rfl, m hp (Or.inl hst)⟩
    · intro h; cases h
    · intro h; cases h
    · intro _ _ hf; cases hf
    · intro _ _ hf; cases hf
    · intro _ h; cases h
    · intro _ h; cases h
  | sdrop hst =>
    refine ⟨?_, c0, z1, ?_, ?_, ?_, ?_, ?_, gf, ?_, ?_, ?_, l, ?_, ?_⟩
    · intro h; rcases h with h | h <;> cases h
    · intro h; cases h
    · intro h; cases h
    · intro h; cases h
    · intro h; cases h
    · intro hp _; exact m hp (Or.inr hst)
    · intro h; cases h
    · intro h; cases h
    · intro h1 hp hf ho; have := k h1 hp hf ho; show (s.zpend || (s.removed && s.present)) = true
      simp [this]
    · intro _ h; cases h
    · intro _ h; cases h
  | move hst hz hp =>
    have hz' : s.zpend = false := by
      rcases hz with h | h
      · simp [Variant.zp] at h
      · exact h
    have hr : s.removed = false := by
      cases h : s.removed
      · rfl
      · have := r3 h; rw [hz'] at this; cases this
    refine ⟨?_, ?_, z1, r1, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_⟩
    · intro _; rfl
    · intro hn; obtain ⟨a, b, _⟩ := c0 hn; exact ⟨a, b, a⟩
    · intro h; dsimp only at h; rw [hr] at h; cases h
    · intro h; dsimp only at h; rw [hr] at h; cases h
    · intro h; dsimp only at h; rw [hr] at h; cases h
    · intro _ h; rcases h with h | h <;> cases h
    · intro h; cases h
    · intro h; cases h
    · intro _ _; exact gf hp
    · intro _ h; cases h
    · intro _ h; cases h
    · intro _ h; cases h
    · intro h1 _ _ hf; dsimp only at hf
      rcases h1 with h1 | h1 | h1
      · cases ho : s.curOld
        · rfl
        · have := k (Or.inl h1) hp hf ho; rw [hz'] at this; cases this
      · cases ho : s.curOld
        · rfl
        · have := k (Or.inr h1) hp hf ho; rw [hz'] at this; cases this
      · exact l h1 hp hf
  | refused hst hz hp =>
    refine ⟨?_, c0, z1, ?_, ?_, ?_, ?_, ?_, gf, ?_, ?_, k, l, ?_, ?_⟩
    · intro h; rcases h with h | h <;> cases h
    · intro h; cases h
    · intro h; cases h
    · intro h; cases h
    · intro h; cases h
    · intro _ _; exact m hp (Or.inr hst)
    · intro h; cases h
    · intro h; cases h
    · intro _ h; cases h
    · intro _ h; cases h
  | pdrop _ hst hr =>
    have hp := p0 (Or.inr hst)
    refine ⟨?_, c0, z1, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_⟩
    · intro h; rcases h with h | h <;> cases h
    · intro h; cases h
    · intro h; cases h
    · intro h; cases h
    · intro h; cases h
    · intro _ _; show (s.zeroOK || s.curNone) = true; simp [r1 hr]
    · intro h; dsimp only at h; rw [hp] at h; cases h
    · intro h; cases h
    · intro h; cases h
    · intro _ h; dsimp only at h; rw [hp] at h; cases h
    · intro _ h; dsimp only at h; rw [hp] at h; cases h
    · intro _ h; cases h
    · intro _ h; cases h
  | commit hst hr he => crush
  | back hst hr => crush
  | rsdrop hst hr =>
    refine ⟨?_, c0, z1, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_⟩
    · intro h; rcases h with h | h <;> cases h
    · intro h; cases h
    · intro h; cases h
    · intro h; cases h
    · intro h; cases h
    · intro _ _; show (s.zeroOK || s.curNone) = true; simp [r1 hr]
    · intro h; cases h
    · intro h; cases h
    · intro h; cases h
    · intro _ h; cases h
    · intro _ h; cases h
    · intro _ h; cases h
    · intro _ h; cases h
  | detach hph hst => crush

theorem reachable_inv {s : S} (h : Reachable .fixed s) : Inv s := by
  induction h with
  | init => exact inv_init
  | step _ hs ih => exact inv_step ih hs

/-- The fixed protocol: a load returns the current value, or zero while
    zero is allowed. -/
theorem reachable_safe {s : S} (h : Reachable .fixed s) (hp : s.present = true) :
    (s.frame = .c ∧ s.curNone = false) ∨ (s.frame = .z ∧ zok s = true) := by
  have hi := reachable_inv h
  rcases hi.gf hp with h1 | h1
  · left; refine ⟨h1, ?_⟩
    cases hn : s.curNone
    · rfl
    · exact absurd h1 (hi.c0 hn).1
  · right; exact h1

/-- A load of a value stored before a returned discard began. -/
def Stale (s : S) : Prop := s.present = true ∧ s.frame = .o

/-- master (no REMOVE events): store, compress, discard (zap no-op), restore. -/
theorem nofix_stale : ∃ s, Reachable .nofix s ∧ Stale s := by
  let s1 : S := { init with frame := .c, curNone := false, zeroOK := false }
  let s2 : S := { s1 with st := .shadow, blob := .c }
  let s3 : S := { s2 with st := .inflight, scratch := .c, present := false }
  let s4 : S := { s3 with st := .compressed }
  let s5 : S := { s4 with ph := .woke, curOld := true, zeroOK := true }
  let s6 : S := { s5 with ph := .zapped }
  let s7 : S := { s6 with ph := .idle, frame := .o, blob := .o, scratch := .o,
                          curNone := true, curOld := false }
  let s8 : S := { s7 with st := .active, present := true, frame := .o }
  have r1 : Reachable .nofix s1 := .step .init (Step.store init rfl)
  have r2 : Reachable .nofix s2 := .step r1 (Step.snap s1 rfl (Or.inl rfl))
  have r3 : Reachable .nofix s3 := .step r2 (Step.move s2 rfl (Or.inl rfl) rfl)
  have r4 : Reachable .nofix s4 := .step r3 (Step.commit s3 rfl (Or.inr rfl) rfl)
  have r5 : Reachable .nofix s5 := .step r4 (Step.begin s4 rfl)
  have r6 : Reachable .nofix s6 := .step r5 (Step.zap s5 rfl)
  have r7 : Reachable .nofix s7 := .step r6 (Step.ret s6 rfl)
  have r8 : Reachable .nofix s8 := .step r7 (Step.copy s7 rfl rfl rfl)
  exact ⟨s8, r8, rfl, rfl⟩

/-- W2 without zpend_: the reader reads with the page ACTIVE (no custody,
    no removed_), the compressor snapshots and MOVEs it out before the zap
    (a no-op then), commits; after the return a fault restores the blob. -/
theorem nozpend_stale : ∃ s, Reachable .nozpend s ∧ Stale s := by
  let s1 : S := { init with frame := .c, curNone := false, zeroOK := false }
  let s2 : S := { s1 with ph := .queued, curOld := true, zeroOK := true }
  let s3 : S := { s2 with ph := .released, zpend := true }
  let s4 : S := { s3 with ph := .woke }
  let s5 : S := { s4 with st := .shadow, blob := .c }
  let s6 : S := { s5 with st := .inflight, scratch := .c, present := false }
  let s7 : S := { s6 with st := .compressed }
  let s8 : S := { s7 with ph := .zapped }
  let s9 : S := { s8 with ph := .idle, frame := .o, blob := .o, scratch := .o,
                          curNone := true, curOld := false }
  let s10 : S := { s9 with st := .active, present := true, frame := .o }
  have r1 : Reachable .nozpend s1 := .step .init (Step.store init rfl)
  have r2 : Reachable .nozpend s2 := .step r1 (Step.begin s1 rfl)
  have r3 : Reachable .nozpend s3 := .step r2 (Step.read s2 rfl)
  have r4 : Reachable .nozpend s4 := .step r3 (Step.wake s3 rfl)
  have r5 : Reachable .nozpend s5 := .step r4 (Step.snap s4 rfl (Or.inl rfl))
  have r6 : Reachable .nozpend s6 := .step r5 (Step.move s5 rfl (Or.inl rfl) rfl)
  have r7 : Reachable .nozpend s7 := .step r6 (Step.commit s6 rfl (Or.inr rfl) rfl)
  have r8 : Reachable .nozpend s8 := .step r7 (Step.zap s7 rfl)
  have r9 : Reachable .nozpend s9 := .step r8 (Step.ret s8 rfl)
  have r10 : Reachable .nozpend s10 := .step r9 (Step.copy s9 rfl rfl rfl)
  exact ⟨s10, r10, rfl, rfl⟩

/-- Post-MOVE ignoring removed_: a reclaim in flight at the read holds the
    pre-discard frame; after the zap (a no-op) and the return it is MOVEd back. -/
theorem nopostmove_stale : ∃ s, Reachable .nopostmove s ∧ Stale s := by
  let s1 : S := { init with frame := .c, curNone := false, zeroOK := false }
  let s2 : S := { s1 with st := .shadow, blob := .c }
  let s3 : S := { s2 with st := .inflight, scratch := .c, present := false }
  let s4 : S := { s3 with ph := .queued, curOld := true, zeroOK := true }
  let s5 : S := { s4 with ph := .released, removed := true, zpend := true }
  let s6 : S := { s5 with ph := .woke }
  let s7 : S := { s6 with ph := .zapped }
  let s8 : S := { s7 with ph := .idle, frame := .o, blob := .o, scratch := .o,
                          curNone := true, curOld := false }
  let s9 : S := { s8 with st := .active, present := true, frame := .o }
  have r1 : Reachable .nopostmove s1 := .step .init (Step.store init rfl)
  have r2 : Reachable .nopostmove s2 := .step r1 (Step.snap s1 rfl (Or.inr rfl))
  have r3 : Reachable .nopostmove s3 := .step r2 (Step.move s2 rfl (Or.inr rfl) rfl)
  have r4 : Reachable .nopostmove s4 := .step r3 (Step.begin s3 rfl)
  have r5 : Reachable .nopostmove s5 := .step r4 (Step.read s4 rfl)
  have r6 : Reachable .nopostmove s6 := .step r5 (Step.wake s5 rfl)
  have r7 : Reachable .nopostmove s7 := .step r6 (Step.zap s6 rfl)
  have r8 : Reachable .nopostmove s8 := .step r7 (Step.ret s7 rfl)
  have r9 : Reachable .nopostmove s9 := .step r8 (Step.back s8 rfl (Or.inl rfl))
  exact ⟨s9, r9, rfl, rfl⟩

end SmashRawDiscard

#print axioms SmashRawDiscard.reachable_safe
#print axioms SmashRawDiscard.nofix_stale
#print axioms SmashRawDiscard.nozpend_stale
#print axioms SmashRawDiscard.nopostmove_stale

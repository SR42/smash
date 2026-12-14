/-
  SmashKernelPin.lean — companion to SmashKernelPin.tla, unbounded.

  The pin protocol of PR #175 (waitpin::KernelGuard; the same per-page pin
  the futex waits use), not the per-syscall wrappers: a guard pins the pages
  a syscall will write (pinWaitIndex: atomic { pins++; settlePinnedLocked },
  settle may fail), write-touches each (a user-mode fault restores a
  protected page), the kernel consumes something, then writes every guarded
  page, then the guard unpins.

  * Pages: an ARBITRARY type ι; the guard's pages: an arbitrary list L
    (any number, repeats allowed).
  * Other threads: any number. Every other pin holder is an environment
    step on a page (pin, with or without a successful settle; unpin of a
    pin it holds), so the per-page pin count is shared, and every
    interleaving of every other guard is included. Each guard is "the"
    guard from its own point of view, so the theorem covers all of them.
  * Compressor: every transition that makes a page inaccessible, in the
    fixed protocol, one atomic step each (each runs entirely under the page
    lock): Phase 3 CAS (lock-free) and flush (pin-checked, mprotect under
    the lock), armReadCheck, escalateToDeepMonitoring, compressPage
    (deferred -> COMPRESSED_SHADOW; non-deferred -> COMPRESSED, PROT_READ or
    PROT_NONE, pending), Phase B shadow reclaim, the deferred sweeper, and
    handleFault for any other application access.

  `reachable_safe`: in every reachable state, while the kernel write is in
  flight every guarded page is PROT_RW, and no consumed message was lost.
  `buggy_lost` (pinning = false, the pre-#175 retry path): one page,
  consume, armReadCheck arms PROT_NONE, the write fails: the message is lost.
-/
namespace SmashKernelPin

inductive St where | active | am | shadow | compressed
  deriving DecidableEq, Repr
inductive Prot where | rw | ro | none
  deriving DecidableEq, Repr
inductive PC where | prep | consumed | after
  deriving DecidableEq, Repr

structure Page where
  st : St
  prot : Prot
  pins : Nat
  pend : Bool

def upd {ι α : Type} [DecidableEq ι] (f : ι → α) (i : ι) (v : α) : ι → α :=
  fun j => if j = i then v else f j

/-- settlePinnedLocked / handleFault succeeded: plain resident, writable. -/
def settled (q : Page) : Page := { q with st := .active, prot := .rw, pend := false }
def settles (q : Page) : Prop := q.st = .compressed ∨ q.st = .shadow ∨ q.st = .am
/-- The guard's write-touch: no fault on a writable page, else handleFault. -/
def touched (q : Page) : Page := if q.prot = .rw then q else settled q

/-- One atomic step on one page by the compressor, by another application
    thread's fault, or by another pin holder. `held`: whether the guard
    holds a pin on this page (another holder can only drop its own). -/
inductive PStep (held : Bool) : Page → Page → Prop where
  | p3cas (q : Page) : q.st = .active → PStep held q { q with st := .am }
  | p3flushPinned (q : Page) : q.st = .am → q.pins > 0 → PStep held q { q with st := .active }
  | p3flush (q : Page) : q.st = .am → q.pins = 0 → PStep held q { q with prot := .ro }
  | armRC (q : Page) : q.pins = 0 → q.st = .active → PStep held q { q with st := .am, prot := .none }
  | esc (q : Page) : q.pins = 0 → q.st = .am → PStep held q { q with prot := .none }
  | compD (q : Page) : q.pins = 0 → (q.st = .active ∨ q.st = .am) →
      PStep held q { q with st := .shadow, prot := .rw }
  | phaseBPinned (q : Page) : q.st = .shadow → q.pins > 0 →
      PStep held q { q with st := .active, prot := .rw }
  | phaseB (q : Page) : q.st = .shadow → q.pins = 0 →
      PStep held q { q with st := .compressed, prot := .none }
  | compND (q : Page) (r : Prot) : q.pins = 0 → (q.st = .active ∨ q.st = .am) → r ≠ .rw →
      PStep held q { q with st := .compressed, prot := r, pend := true }
  | sweep (q : Page) : q.st = .compressed → q.pend = true →
      PStep held q { q with prot := .none, pend := false }
  | fault (q : Page) : q.prot ≠ .rw → PStep held q (settled q)
  | otherPin (q : Page) : PStep held q { q with pins := q.pins + 1 }
  | otherPinSettle (q : Page) : settles q → PStep held q { settled q with pins := q.pins + 1 }
  | otherUnpin (q : Page) : (if held then 1 else 0) < q.pins →
      PStep held q { q with pins := q.pins - 1 }

structure Sys (ι : Type) where
  pg : ι → Page
  held : ι → Bool
  ready : ι → Bool
  pc : PC
  lost : Bool

/-- The guard pinned page q: pins++, settle succeeds or not. -/
def PinRes (q q' : Page) : Prop :=
  q' = { q with pins := q.pins + 1 } ∨ (settles q ∧ q' = { settled q with pins := q.pins + 1 })

def anyBad {ι : Type} (pg : ι → Page) (L : List ι) : Bool := L.any (fun p => decide ((pg p).prot ≠ .rw))

inductive Step {ι : Type} [DecidableEq ι] (pinning : Bool) (L : List ι) : Sys ι → Sys ι → Prop where
  | page (s : Sys ι) (p : ι) (q' : Page) : PStep (s.held p) (s.pg p) q' →
      Step pinning L s { s with pg := upd s.pg p q' }
  | pin (s : Sys ι) (p : ι) (q' : Page) : pinning = true → s.pc = .prep → s.held p = false →
      PinRes (s.pg p) q' → Step pinning L s { s with pg := upd s.pg p q', held := upd s.held p true }
  | touch (s : Sys ι) (p : ι) : s.pc = .prep → s.held p = true →
      Step pinning L s { s with pg := upd s.pg p (touched (s.pg p)), ready := upd s.ready p true }
  | consume (s : Sys ι) : s.pc = .prep → (pinning = true → ∀ p, p ∈ L → s.ready p = true) →
      Step pinning L s { s with pc := .consumed }
  | write (s : Sys ι) : s.pc = .consumed →
      Step pinning L s { s with pc := .after, lost := s.lost || anyBad s.pg L }
  | unpin (s : Sys ι) (p : ι) : s.pc = .after → s.held p = true →
      Step pinning L s { s with pg := upd s.pg p { s.pg p with pins := (s.pg p).pins - 1 },
                                held := upd s.held p false, ready := upd s.ready p false }

def init (ι : Type) : Sys ι :=
  ⟨fun _ => ⟨.active, .rw, 0, false⟩, fun _ => false, fun _ => false, .prep, false⟩

inductive Reachable {ι : Type} [DecidableEq ι] (pinning : Bool) (L : List ι) : Sys ι → Prop where
  | init : Reachable pinning L (init ι)
  | step {s t : Sys ι} : Reachable pinning L s → Step pinning L s t → Reachable pinning L t

/-- While the kernel write is in flight, every guarded page is writable. -/
def InFlightWritable {ι : Type} (L : List ι) (s : Sys ι) : Prop :=
  s.pc = .consumed → ∀ p, p ∈ L → (s.pg p).prot = .rw

-- ── invariant ────────────────────────────────────────────────────────────

def PageInv (q : Page) (held ready : Bool) : Prop :=
  (q.st = .compressed → q.prot ≠ .rw)
  ∧ (ready = true → held = true)
  ∧ (held = true → 1 ≤ q.pins)
  ∧ (ready = true → q.prot = .rw)

def Inv {ι : Type} (L : List ι) (s : Sys ι) : Prop :=
  (∀ p, PageInv (s.pg p) (s.held p) (s.ready p))
  ∧ (s.pc = .consumed → ∀ p, p ∈ L → s.ready p = true)
  ∧ s.lost = false

/-- A page with pins = 0 is not ready (ready → held → pins ≥ 1). -/
theorem not_ready_of_unpinned {q : Page} {h r : Bool} (hi : PageInv q h r) (h0 : q.pins = 0) :
    r = false := by
  obtain ⟨_, hrh, hhp, _⟩ := hi
  cases r
  · rfl
  · have := hhp (hrh rfl); rw [h0] at this; exact absurd this (by decide)

theorem pstep_inv {q q' : Page} {h r : Bool} (hs : PStep h q q') (hi : PageInv q h r) :
    PageInv q' h r := by
  have hi0 := hi
  obtain ⟨hc, hrh, hhp, hrw⟩ := hi
  -- the step makes the page non-writable only on an unpinned (so not ready) page
  have unready : q.pins = 0 → ∀ x, r = true → x := fun h0 x hr => by
    have := not_ready_of_unpinned hi0 h0; rw [this] at hr; cases hr
  cases hs with
  | p3cas h1 => exact ⟨(fun hst => by cases hst), hrh, hhp, hrw⟩
  | p3flushPinned h1 h2 => exact ⟨(fun hst => by cases hst), hrh, hhp, hrw⟩
  | p3flush h1 h2 => exact ⟨(fun hst => by rw [h1] at hst; cases hst), hrh, hhp, fun hr => unready h2 _ hr⟩
  | armRC h1 h2 => exact ⟨(fun hst => by cases hst), hrh, hhp, fun hr => unready h1 _ hr⟩
  | esc h1 h2 => exact ⟨(fun hst => by rw [h2] at hst; cases hst), hrh, hhp, fun hr => unready h1 _ hr⟩
  | compD h1 h2 => exact ⟨(fun hst => by cases hst), hrh, hhp, fun _ => rfl⟩
  | phaseBPinned h1 h2 => exact ⟨(fun hst => by cases hst), hrh, hhp, fun _ => rfl⟩
  | phaseB h1 h2 => exact ⟨(fun _ hp => by cases hp), hrh, hhp, fun hr => unready h2 _ hr⟩
  | compND r' h1 h2 h3 => exact ⟨fun _ => h3, hrh, hhp, fun hr => unready h1 _ hr⟩
  | sweep h1 h2 =>
      refine ⟨(fun _ hp => by cases hp), hrh, hhp, fun hr => ?_⟩
      exact absurd (hrw hr) (hc h1)
  | fault _ => exact ⟨(fun hst => by cases hst), hrh, hhp, fun _ => rfl⟩
  | otherPin => exact ⟨hc, hrh, fun hh => Nat.le_succ_of_le (hhp hh), hrw⟩
  | otherPinSettle _ =>
      exact ⟨(fun hst => by cases hst), hrh, fun _ => Nat.succ_le_succ (Nat.zero_le _), fun _ => rfl⟩
  | otherUnpin h1 =>
      refine ⟨hc, hrh, fun hh => ?_, hrw⟩
      rw [hh] at h1
      exact Nat.le_sub_one_of_lt h1

theorem pin_inv {q q' : Page} {r : Bool} (hi : PageInv q false r) (hp : PinRes q q') :
    PageInv q' true r := by
  obtain ⟨hc, hrh, _, _⟩ := hi
  have hr : r = false := by cases r; rfl; exact absurd (hrh rfl) (by decide)
  subst hr
  rcases hp with h | ⟨_, h⟩ <;> subst h
  · exact ⟨hc, (fun hr => by cases hr), fun _ => Nat.succ_le_succ (Nat.zero_le _), (fun hr => by cases hr)⟩
  · exact ⟨(fun hst => by cases hst), (fun hr => by cases hr), fun _ => Nat.succ_le_succ (Nat.zero_le _),
      (fun hr => by cases hr)⟩

theorem touched_rw (q : Page) : (touched q).prot = .rw := by
  unfold touched; by_cases h : q.prot = .rw
  · simp only [h, ↓reduceIte]
  · simp only [h, ↓reduceIte]; rfl

theorem touch_inv {q : Page} {r : Bool} (hi : PageInv q true r) : PageInv (touched q) true true := by
  obtain ⟨hc, _, hhp, _⟩ := hi
  refine ⟨?_, (fun _ => rfl), ?_, (fun _ => touched_rw q)⟩
  · intro hst
    unfold touched at hst ⊢; by_cases h : q.prot = .rw
    · simp only [h, ↓reduceIte] at hst ⊢; exact absurd h (hc hst)
    · simp only [h, ↓reduceIte] at hst; cases hst
  · intro _
    unfold touched; by_cases h : q.prot = .rw
    · simp only [h, ↓reduceIte]; exact hhp rfl
    · simp only [h, ↓reduceIte]; exact hhp rfl

theorem unpin_inv {q : Page} {r : Bool} (hi : PageInv q true r) :
    PageInv { q with pins := q.pins - 1 } false false :=
  ⟨hi.1, (fun h => by cases h), (fun h => by cases h), (fun h => by cases h)⟩

theorem upd_eq {ι α : Type} [DecidableEq ι] (f : ι → α) (p : ι) (v : α) : upd f p v p = v := by
  unfold upd; simp only [↓reduceIte]

theorem upd_ne {ι α : Type} [DecidableEq ι] (f : ι → α) {p j : ι} (v : α) (h : j ≠ p) :
    upd f p v j = f j := by
  unfold upd; simp only [h, ↓reduceIte]

/-- Pointwise invariant after replacing page `p` (no funext: pointwise only). -/
theorem upd_inv {ι : Type} [DecidableEq ι] {pg : ι → Page} {hd rd : ι → Bool} {p : ι} {q : Page}
    (hall : ∀ j, j ≠ p → PageInv (pg j) (hd j) (rd j)) (hp : PageInv q (hd p) (rd p)) :
    ∀ j, PageInv (upd pg p q j) (hd j) (rd j) := by
  intro j; by_cases hj : j = p
  · subst hj; rw [upd_eq]; exact hp
  · rw [upd_ne _ _ hj]; exact hall j hj

theorem anyBad_false {ι : Type} (pg : ι → Page) :
    ∀ L : List ι, (∀ p, p ∈ L → (pg p).prot = .rw) → anyBad pg L = false
  | [], _ => rfl
  | a :: l, h => by
      unfold anyBad; rw [List.any_cons]
      have ha : (pg a).prot = .rw := h a (List.mem_cons_self ..)
      have hl : anyBad pg l = false := anyBad_false pg l (fun p hp => h p (List.mem_cons_of_mem _ hp))
      unfold anyBad at hl; rw [hl]; simp [ha]

theorem inv_init {ι : Type} (L : List ι) : Inv L (init ι) :=
  ⟨fun _ => ⟨(fun h => by cases h), (fun h => by cases h), (fun h => by cases h), (fun h => by cases h)⟩,
   (fun h => by cases h), rfl⟩

theorem inv_step {ι : Type} [DecidableEq ι] (L : List ι) {s t : Sys ι}
    (hi : Inv L s) (hs : Step true L s t) : Inv L t := by
  obtain ⟨hall, hcons, hl⟩ := hi
  cases hs with
  | page p q' hps =>
      exact ⟨upd_inv (fun j _ => hall j) (pstep_inv hps (hall p)), hcons, hl⟩
  | pin p q' _ hpc hh hres =>
      have h0 := hall p; rw [hh] at h0
      refine ⟨upd_inv (hd := upd s.held p true) (fun j hj => ?_) ?_, (fun h => by rw [hpc] at h; cases h), hl⟩
      · rw [upd_ne _ _ hj]; exact hall j
      · rw [upd_eq]; exact pin_inv h0 hres
  | touch p hpc hh =>
      have h0 := hall p; rw [hh] at h0
      refine ⟨upd_inv (rd := upd s.ready p true) (fun j hj => ?_) ?_, (fun h => by rw [hpc] at h; cases h), hl⟩
      · rw [upd_ne _ _ hj]; exact hall j
      · rw [upd_eq, hh]; exact touch_inv h0
  | consume hpc hready => exact ⟨hall, (fun _ => hready rfl), hl⟩
  | write hpc =>
      refine ⟨hall, (fun h => by cases h), ?_⟩
      have hw : ∀ p, p ∈ L → (s.pg p).prot = .rw := fun p hp => (hall p).2.2.2 (hcons hpc p hp)
      show (s.lost || anyBad s.pg L) = false
      rw [hl, anyBad_false s.pg L hw]; rfl
  | unpin p hpc hh =>
      have h0 := hall p; rw [hh] at h0
      refine ⟨upd_inv (hd := upd s.held p false) (rd := upd s.ready p false) (fun j hj => ?_) ?_,
        (fun h => by rw [hpc] at h; cases h), hl⟩
      · rw [upd_ne _ _ hj, upd_ne _ _ hj]; exact hall j
      · rw [upd_eq, upd_eq]; exact unpin_inv h0

theorem reachable_inv {ι : Type} [DecidableEq ι] (L : List ι) {s : Sys ι}
    (h : Reachable true L s) : Inv L s := by
  induction h with
  | init => exact inv_init L
  | step _ hs ih => exact inv_step L ih hs

/-- Fixed protocol, any pages, any guard page list, any other pin holders,
    any interleaving with every compressor path: while the kernel write is
    in flight every guarded page is writable, and no message is lost. -/
theorem reachable_safe {ι : Type} [DecidableEq ι] (L : List ι) {s : Sys ι}
    (h : Reachable true L s) : InFlightWritable L s ∧ s.lost = false := by
  obtain ⟨hall, hcons, hl⟩ := reachable_inv L h
  exact ⟨fun hpc p hp => (hall p).2.2.2 (hcons hpc p hp), hl⟩

/-- No pin (the pre-#175 retry path): consume, armReadCheck arms PROT_NONE
    on the unpinned page, the kernel write fails: the message is lost. -/
theorem buggy_lost : ∃ s, Reachable (ι := Unit) false [()] s ∧ ¬ InFlightWritable [()] s
    ∧ ∃ t, Reachable (ι := Unit) false [()] t ∧ t.lost = true := by
  let s0 := init Unit
  let s1 : Sys Unit := { s0 with pc := .consumed }
  let q2 : Page := { s1.pg () with st := .am, prot := .none }
  let s2 : Sys Unit := { s1 with pg := upd s1.pg () q2 }
  let s3 : Sys Unit := { s2 with pc := .after, lost := s2.lost || anyBad s2.pg [()] }
  have r1 : Reachable false [()] s1 := .step .init (Step.consume s0 rfl (fun h => by cases h))
  have r2 : Reachable false [()] s2 := .step r1 (Step.page s1 () q2 (PStep.armRC _ rfl rfl))
  have r3 : Reachable false [()] s3 := .step r2 (Step.write s2 rfl)
  refine ⟨s2, r2, fun h => ?_, s3, r3, rfl⟩
  have := h rfl () (List.mem_singleton.mpr rfl)
  cases this

end SmashKernelPin

#print axioms SmashKernelPin.reachable_safe
#print axioms SmashKernelPin.buggy_lost

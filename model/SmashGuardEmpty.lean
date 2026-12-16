/-
  SmashGuardEmpty.lean — companion to SmashGuardEmpty.tla, unbounded.

  Which pages the syscall guard write-touches. Before a syscall the guard
  pins every smash page of the ranges it derived (pinWaitIndex: atomic
  { pins++; settlePinnedLocked }), then checks the `settled` hook and, if the
  page is not settled, writes one byte of it (an atomic OR of 0) so that a
  protected / reclaimed page is restored in user mode before the kernel
  accesses it. The ranges over-approximate (write()'s variant descriptions
  read pointer/length pairs out of ordinary data), so they cover freed
  (EMPTY) pages. Before the fix `settled` was "ACTIVE": an EMPTY,
  decommitted page was touched, and the zero page became a private frame
  the allocator believes it released (RSS that nothing frees).

  * Pages: an ARBITRARY type ι; the guard's pages: an arbitrary list L. Each
    page belongs to the calling thread (`guard`: the buffer the kernel will
    access), to some other thread, or to nobody (free).
  * Other threads and the allocator, any number, any interleaving, one
    atomic step on one page each: allocate a free page, write an owned page
    (faulting it back if it is inaccessible), free an owned page (the
    release hook leaves the page as it is: still inaccessible if it was
    compressed), decommit a free page (MADV_DONTNEED + zero-fill; the
    allocator now believes the page holds no frame), fault on any
    inaccessible in-use page (handleFault restores it), pin / pin+settle /
    unpin by other pin holders. The compressor: compress + reclaim any
    unpinned ACTIVE page.
  * The guard: pin, check, touch each page of L in any order (per page in
    that order), then the kernel accesses the caller's pages of L, then the
    guard unpins.

  `reachable_safe` (fix: settled = ACTIVE or EMPTY; settlePinnedLocked does
  not fail): in every reachable state, no free page the allocator believes
  released holds a frame, and the kernel never met an inaccessible page of
  the caller's buffer.
  `master_hidden_frame` (settled = ACTIVE): one free decommitted page in the
  guard's range; pin, check, touch: it holds a frame the allocator believes
  released.
-/
namespace SmashGuardEmpty

inductive St where | empty | active | compressed
  deriving DecidableEq, Repr
inductive Own where | guard | other | none
  deriving DecidableEq, Repr
inductive Mode where | master | fix
  deriving DecidableEq, Repr
inductive PC where | prep | after
  deriving DecidableEq, Repr

structure Page where
  st : St
  acc : Bool      -- an access does not fault (a frame or the zero page, RW)
  frame : Bool    -- a private frame is mapped (RSS)
  rel : Bool      -- the allocator decommitted it and has not handed it out since
  own : Own
  pins : Nat
  held : Bool     -- the guard holds a pin on it
  checked : Bool
  dec : Bool      -- the guard decided to touch it
  touched : Bool

def upd {ι α : Type} [DecidableEq ι] (f : ι → α) (i : ι) (v : α) : ι → α :=
  fun j => if j = i then v else f j

/-- The guard's `settled` hook: no touch needed. -/
def settledSt : Mode → St → Bool
  | .master, s => decide (s = .active)
  | .fix, s => decide (s = .active) || decide (s = .empty)

/-- A restore (decompress) or zero-fill: ACTIVE, accessible, a frame. -/
def restore (q : Page) : Page := { q with st := .active, acc := true, frame := true }

/-- One atomic step on one page by another thread, the allocator, the
    compressor, or another pin holder. -/
inductive PStep : Page → Page → Prop where
  | alloc (q : Page) : q.st = .empty → q.own = .none →
      PStep q { q with st := .active, own := .other, rel := false }
  | write (q : Page) : q.own = .other → q.acc = true → PStep q { q with frame := true }
  | free (q : Page) : q.own = .other → PStep q { q with st := .empty, own := .none }
  | decommit (q : Page) : q.st = .empty → q.own = .none → q.rel = false →
      PStep q { q with acc := true, frame := false, rel := true }
  | fault (q : Page) : q.acc = false → q.st ≠ .empty → PStep q (restore q)
  | compress (q : Page) : q.st = .active → q.pins = 0 →
      PStep q { q with st := .compressed, acc := false, frame := false }
  | otherPin (q : Page) : PStep q { q with pins := q.pins + 1 }
  | otherPinSettle (q : Page) : q.st = .compressed → PStep q { restore q with pins := q.pins + 1 }
  | otherUnpin (q : Page) : (if q.held then 1 else 0) < q.pins → PStep q { q with pins := q.pins - 1 }

/-- The guard's pin: pins++, settle a compressed page (or, if settles may
    fail, leave it). -/
def pinBase (q : Page) : Page := { q with pins := q.pins + 1, held := true }
def PinRes (sf : Bool) (q q' : Page) : Prop :=
  (q.st ≠ .compressed ∧ q' = pinBase q) ∨ (q.st = .compressed ∧ q' = restore (pinBase q)) ∨
  (sf = true ∧ q' = pinBase q)

/-- The guard's write-touch of a page it decided to touch. -/
def touchRes (q : Page) : Page :=
  let r := if q.dec then (if q.acc then { q with frame := true }
                          else if q.st ≠ .empty then restore q else q)
           else q
  { r with touched := true }

def bad (q : Page) : Bool := decide (q.own = .guard) && !q.acc
def kwrite (q : Page) : Page := if q.own = .guard ∧ q.acc = true then { q with frame := true } else q

structure Sys (ι : Type) where
  pg : ι → Page
  pc : PC
  kfault : Bool

inductive Step {ι : Type} [DecidableEq ι] (m : Mode) (sf : Bool) (L : List ι) : Sys ι → Sys ι → Prop where
  | page (s : Sys ι) (p : ι) (q' : Page) : PStep (s.pg p) q' → Step m sf L s { s with pg := upd s.pg p q' }
  | pin (s : Sys ι) (p : ι) (q' : Page) : s.pc = .prep → (s.pg p).held = false → PinRes sf (s.pg p) q' →
      Step m sf L s { s with pg := upd s.pg p q' }
  | check (s : Sys ι) (p : ι) : s.pc = .prep → (s.pg p).held = true → (s.pg p).checked = false →
      Step m sf L s { s with pg := upd s.pg p { s.pg p with checked := true,
                                                            dec := !settledSt m (s.pg p).st } }
  | touch (s : Sys ι) (p : ι) : (s.pg p).checked = true → (s.pg p).touched = false →
      Step m sf L s { s with pg := upd s.pg p (touchRes (s.pg p)) }
  | kernel (s : Sys ι) : s.pc = .prep → (∀ p, p ∈ L → (s.pg p).touched = true) →
      Step m sf L s { pg := fun p => kwrite (s.pg p), pc := .after,
                      kfault := s.kfault || L.any (fun p => bad (s.pg p)) }
  | unpin (s : Sys ι) (p : ι) : s.pc = .after → (s.pg p).held = true →
      Step m sf L s { s with pg := upd s.pg p { s.pg p with pins := (s.pg p).pins - 1, held := false,
                                                            checked := false, dec := false, touched := false } }

/-- A start state: no guard pins yet; the caller's pages are in use and
    accessible or compressed; free pages are EMPTY; no hidden frame. -/
def InitPage (q : Page) : Prop :=
  q.pins = 0 ∧ q.held = false ∧ q.checked = false ∧ q.dec = false ∧ q.touched = false ∧
  (q.own = .none ↔ q.st = .empty) ∧
  (q.own = .guard → (q.st = .active ∧ q.acc = true) ∨ q.st = .compressed) ∧
  (q.own ≠ .none → q.rel = false) ∧
  ¬(q.st = .empty ∧ q.rel = true ∧ q.frame = true)

inductive Reachable {ι : Type} [DecidableEq ι] (m : Mode) (sf : Bool) (L : List ι) : Sys ι → Prop where
  | init (s : Sys ι) : s.pc = .prep → s.kfault = false → (∀ p, InitPage (s.pg p)) → Reachable m sf L s
  | step {s t : Sys ι} : Reachable m sf L s → Step m sf L s t → Reachable m sf L t

def Hidden (q : Page) : Prop := q.st = .empty ∧ q.rel = true ∧ q.frame = true

-- ── invariant (fix, settles do not fail) ──────────────────────────────────

structure PI (q : Page) : Prop where
  noneEmpty : q.own = .none ↔ q.st = .empty
  guardOk : q.own = .guard → (q.st = .active ∧ q.acc = true) ∨ q.st = .compressed
  relOwn : q.own ≠ .none → q.rel = false
  noHidden : ¬ Hidden q
  heldPins : q.held = true → 1 ≤ q.pins
  heldNotComp : q.held = true → q.st ≠ .compressed
  checkedHeld : q.checked = true → q.held = true
  decFalse : q.dec = false
  touchedChecked : q.touched = true → q.checked = true

def Inv {ι : Type} (s : Sys ι) : Prop := s.kfault = false ∧ ∀ p, PI (s.pg p)

theorem init_pi (q : Page) (h : InitPage q) : PI q := by
  obtain ⟨hp, hh, hc, hd, ht, hn, hg, hr, hx⟩ := h
  exact ⟨hn, hg, hr, hx, by simp [hh], by simp [hh], by simp [hc], hd, by simp [ht]⟩

theorem pstep_pi {q q' : Page} (hq : PI q) (h : PStep q q') : PI q' := by
  obtain ⟨hn, hg, hr, hx, hhp, hhc, hch, hd, htc⟩ := hq
  simp only [Hidden] at hx
  cases h with
  | alloc hst hown =>
    exact ⟨by simp, by simp, by simp, by simp [Hidden], hhp, by simp, hch, hd, htc⟩
  | write hown hacc =>
    have hrel := hr (by simp [hown])
    exact ⟨hn, by simp [hown], hr, by simp [Hidden, hrel], hhp, hhc, hch, hd, htc⟩
  | free hown =>
    have hrel := hr (by simp [hown])
    exact ⟨by simp, by simp, by simp, by simp [Hidden, hrel], hhp, by simp, hch, hd, htc⟩
  | decommit hst hown hrl =>
    exact ⟨hn, by simp [hown], by simp [hown], by simp [Hidden], hhp, hhc, hch, hd, htc⟩
  | fault hacc hst =>
    have hno : q.own ≠ .none := fun h0 => hst (hn.mp h0)
    exact ⟨by simp [restore, hno], by simp [restore], hr, by simp [Hidden, restore],
      hhp, by simp [restore], hch, hd, htc⟩
  | compress hst hpins =>
    have hnh : q.held = false := by
      cases hq' : q.held
      · rfl
      · have h1 := hhp hq'; rw [hpins] at h1; exact absurd h1 (by decide)
    have hno : q.own ≠ .none := fun h0 => by rw [hn.mp h0] at hst; cases hst
    exact ⟨by simp [hno], by simp, hr, by simp [Hidden], by simp [hnh], by simp [hnh],
      fun h1 => absurd (hch h1) (by simp [hnh]), hd, htc⟩
  | otherPin =>
    exact ⟨hn, hg, hr, by simpa [Hidden] using hx, fun h1 => by have := hhp h1; simp, hhc, hch, hd, htc⟩
  | otherPinSettle hst =>
    have hno : q.own ≠ .none := fun h0 => by rw [hn.mp h0] at hst; cases hst
    exact ⟨by simp [restore, hno], by simp [restore], hr, by simp [Hidden, restore],
      by simp [restore], by simp [restore], hch, hd, htc⟩
  | otherUnpin hlt =>
    refine ⟨hn, hg, hr, by simpa [Hidden] using hx, ?_, hhc, hch, hd, htc⟩
    intro h1
    have h1' : q.held = true := h1
    rw [h1'] at hlt
    show 1 ≤ q.pins - 1
    simp at hlt; exact Nat.le_sub_of_add_le hlt

theorem pin_pi {q q' : Page} (hq : PI q) (hheld : q.held = false) (h : PinRes false q q') : PI q' := by
  obtain ⟨hn, hg, hr, hx, hhp, hhc, hch, hd, htc⟩ := hq
  rcases h with ⟨hst, rfl⟩ | ⟨hst, rfl⟩ | ⟨hf, _⟩
  · exact ⟨hn, hg, hr, hx, by simp [pinBase], fun _ => hst, by intro; simp [pinBase], hd,
      fun ht => by have := hch (htc ht); simp [hheld] at this⟩
  · have hno : q.own ≠ .none := fun h0 => by rw [hn.mp h0] at hst; cases hst
    refine ⟨?_, ?_, hr, ?_, ?_, ?_, ?_, hd, ?_⟩
    · simp [restore, pinBase]; exact hno
    · intro _; simp [restore, pinBase]
    · simp [Hidden, restore, pinBase]
    · intro _; simp [restore, pinBase]
    · intro _; simp [restore, pinBase]
    · intro _; simp [restore, pinBase]
    · intro ht; have := hch (htc ht); simp [hheld] at this
  · cases hf

theorem upd_self {ι α : Type} [DecidableEq ι] (f : ι → α) (i : ι) (v : α) : upd f i v i = v := by
  simp [upd]
theorem upd_other {ι α : Type} [DecidableEq ι] (f : ι → α) (i j : ι) (v : α) (h : j ≠ i) :
    upd f i v j = f j := by
  simp [upd, h]

/-- `List.any_eq_false` without its Quot.sound dependency. -/
theorem any_false {α : Type} (f : α → Bool) : ∀ (L : List α), (∀ x, x ∈ L → f x = false) → L.any f = false
  | [], _ => rfl
  | x :: xs, h => by
    simp only [List.any, h x (List.Mem.head xs), Bool.false_or]
    exact any_false f xs (fun y hy => h y (List.Mem.tail x hy))

theorem check_pi {q : Page} (hq : PI q) (hheld : q.held = true) :
    PI { q with checked := true, dec := !settledSt .fix q.st } := by
  obtain ⟨hn, hg, hr, hx, hhp, hhc, hch, hd, htc⟩ := hq
  have hset : settledSt .fix q.st = true := by
    have hnc := hhc hheld
    cases hs : q.st with
    | compressed => exact absurd hs hnc
    | active => simp [settledSt]
    | empty => simp [settledSt]
  exact ⟨hn, hg, hr, hx, hhp, hhc, fun _ => hheld, by simp [hset], fun _ => rfl⟩

theorem touch_pi {q : Page} (hq : PI q) (hchk : q.checked = true) : PI (touchRes q) := by
  obtain ⟨hn, hg, hr, hx, hhp, hhc, hch, hd, htc⟩ := hq
  have ht : touchRes q = { q with touched := true } := by simp [touchRes, hd]
  rw [ht]
  exact ⟨hn, hg, hr, hx, hhp, hhc, hch, hd, fun _ => hchk⟩

theorem reachable_inv {ι : Type} [DecidableEq ι] (L : List ι) (s : Sys ι)
    (h : Reachable .fix false L s) : Inv s := by
  induction h with
  | init t _ hk hp => exact ⟨hk, fun p => init_pi _ (hp p)⟩
  | @step t u _ hstep ih =>
    obtain ⟨hk, hp⟩ := ih
    cases hstep with
    | page p q' hps =>
      refine ⟨hk, fun j => ?_⟩
      by_cases hj : j = p
      · subst hj; dsimp only; rw [upd_self]; exact pstep_pi (hp j) hps
      · dsimp only; rw [upd_other _ _ _ _ hj]; exact hp j
    | pin p q' _ hheld hres =>
      refine ⟨hk, fun j => ?_⟩
      by_cases hj : j = p
      · subst hj; dsimp only; rw [upd_self]; exact pin_pi (hp j) hheld hres
      · dsimp only; rw [upd_other _ _ _ _ hj]; exact hp j
    | check p _ hheld _ =>
      refine ⟨hk, fun j => ?_⟩
      by_cases hj : j = p
      · subst hj; dsimp only; rw [upd_self]; exact check_pi (hp j) hheld
      · dsimp only; rw [upd_other _ _ _ _ hj]; exact hp j
    | touch p hchk _ =>
      refine ⟨hk, fun j => ?_⟩
      by_cases hj : j = p
      · subst hj; dsimp only; rw [upd_self]; exact touch_pi (hp j) hchk
      · dsimp only; rw [upd_other _ _ _ _ hj]; exact hp j
    | kernel _ hall =>
      refine ⟨?_, fun j => ?_⟩
      · show (t.kfault || L.any (fun p => bad (t.pg p))) = false
        rw [hk, Bool.false_or]
        apply any_false
        intro p hpL
        obtain ⟨hn, hg, hr, hx, hhp, hhc, hch, hd, htc⟩ := hp p
        have hnc := hhc (hch (htc (hall p hpL)))
        cases hown : (t.pg p).own with
        | guard =>
          rcases hg hown with ⟨_, ha⟩ | hc
          · simp [bad, hown, ha]
          · exact absurd hc hnc
        | other => simp [bad, hown]
        | none => simp [bad, hown]
      · show PI (kwrite (t.pg j))
        obtain ⟨hn, hg, hr, hx, hhp, hhc, hch, hd, htc⟩ := hp j
        unfold kwrite
        split
        · rename_i hc
          obtain ⟨hgd, _⟩ := hc
          have hne : (t.pg j).st ≠ .empty := by
            rcases hg hgd with ⟨h1, _⟩ | h1 <;> rw [h1] <;> simp
          exact ⟨hn, hg, hr, fun ⟨hs, _, _⟩ => hne hs, hhp, hhc, hch, hd, htc⟩
        · exact ⟨hn, hg, hr, hx, hhp, hhc, hch, hd, htc⟩
    | unpin p _ hheld =>
      refine ⟨hk, fun j => ?_⟩
      by_cases hj : j = p
      · subst hj; dsimp only; rw [upd_self]
        obtain ⟨hn, hg, hr, hx, hhp, hhc, hch, hd, htc⟩ := hp j
        exact ⟨hn, hg, hr, hx, by simp, by simp, by simp, rfl, by simp⟩
      · dsimp only; rw [upd_other _ _ _ _ hj]; exact hp j

/-- The fix: no hidden frame, and the kernel never met an inaccessible page
    of the caller's buffer, in every reachable state. -/
theorem reachable_safe {ι : Type} [DecidableEq ι] (L : List ι) (s : Sys ι)
    (h : Reachable .fix false L s) : s.kfault = false ∧ ∀ p, ¬ Hidden (s.pg p) := by
  obtain ⟨hk, hp⟩ := reachable_inv L s h
  exact ⟨hk, fun p => (hp p).noHidden⟩

-- ── before the fix: a hidden frame ────────────────────────────────────────

/-- A free page, decommitted (the zero page mapped): what the guard's
    over-approximated range covers. -/
def freePage : Page :=
  ⟨.empty, true, false, true, .none, 0, false, false, false, false⟩

def s0 : Sys Unit := ⟨fun _ => freePage, .prep, false⟩

theorem master_hidden_frame :
    ∃ s : Sys Unit, Reachable .master false [()] s ∧ Hidden (s.pg ()) := by
  have r0 : Reachable .master false [()] s0 := by
    refine Reachable.init s0 rfl rfl (fun _ => ?_)
    simp [InitPage, s0, freePage]
  let q1 := pinBase freePage
  have r1 : Reachable .master false [()] { s0 with pg := upd s0.pg () q1 } :=
    Reachable.step r0 (Step.pin s0 () q1 rfl rfl (Or.inl ⟨by simp [s0, freePage], rfl⟩))
  let s1 : Sys Unit := { s0 with pg := upd s0.pg () q1 }
  let q2 : Page := { s1.pg () with checked := true, dec := !settledSt .master (s1.pg ()).st }
  have r2 : Reachable .master false [()] { s1 with pg := upd s1.pg () q2 } :=
    Reachable.step r1 (Step.check s1 () rfl (by simp [s1, upd, q1, pinBase]) (by simp [s1, upd, q1, pinBase, freePage]))
  let s2 : Sys Unit := { s1 with pg := upd s1.pg () q2 }
  have r3 : Reachable .master false [()] { s2 with pg := upd s2.pg () (touchRes (s2.pg ())) } :=
    Reachable.step r2 (Step.touch s2 () (by simp [s2, upd, q2]) (by simp [s2, s1, upd, q2, q1, pinBase, freePage]))
  refine ⟨_, r3, ?_⟩
  simp [Hidden, upd, touchRes, s2, s1, q2, q1, pinBase, settledSt, freePage]

end SmashGuardEmpty

#print axioms SmashGuardEmpty.reachable_safe
#print axioms SmashGuardEmpty.master_hidden_frame

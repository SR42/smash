/-
  Lean 4 companion to model/SmashNonDeferredFail.tla.

  compressPage's NON-deferred standard path (SMASH_DEFERRED_RECLAIM=0), the
  three post-snapshot give-up exits (ratio gate 3548-3592, store full
  3614-3624, FixAv double failure 3739-3748 at 84f0bb9). Slots range over an
  arbitrary type σ, values over Int. Allocation (takeSlot) needs only the
  slab lock, never the page lock.

  Modes (protection and the compressor's position folded together; the TLA+
  model keeps them separate):
    idle      PROT_RW, compressor not on the page
    ro        PROT_READ set, compressor holds the page lock; snapshot taken
              and zeroFreeSlots masks interleave with allocs/frees
    exit      give-up decided (page still PROT_READ)
    copy      BUGGY (master): page made PROT_RW (mprotect, or a destructive
              remapPages giving a zero page) and the snapshot not yet copied
              back -- app stores land here, then the memcpy overwrites them
    populate  FIX: destructive remap kept PROT_NONE (mem zero)
    unprot    FIX: snapshot populated while PROT_NONE, not yet RW

  Results: `fixed_safe` -- in every reachable state of the fixed exit an
  accessible page holds every allocated, written slot's last store.
  `writeback_violates` -- master reaches an accessible page that does not.
-/

set_option linter.unusedSectionVars false

namespace SmashNonDeferredFail

inductive Variant where
  | writeback | fixed | handback
  deriving DecidableEq, Repr

inductive Mode where
  | idle | ro | exit | copy | populate | unprot | roIdle
  deriving DecidableEq, Repr

def readable : Mode → Bool
  | .idle | .ro | .exit | .copy | .roIdle => true
  | .populate | .unprot => false

structure State (σ : Type) where
  mode    : Mode
  mem     : σ → Int
  snap    : σ → Int
  free    : σ → Bool
  logical : σ → Option Int

variable {σ : Type} [DecidableEq σ]

def upd {α : Type} (f : σ → α) (x : σ) (a : α) : σ → α :=
  fun y => if y = x then a else f y

def init : State σ :=
  { mode := .idle, mem := fun _ => 0, snap := fun _ => 0, free := fun _ => true,
    logical := fun _ => none }

inductive Step (v : Variant) : State σ → State σ → Prop
  | alloc (s : State σ) (x : σ) (h : s.free x = true) :
      Step v s { s with free := upd s.free x false, logical := upd s.logical x none }
  | dealloc (s : State σ) (x : σ) (h : s.free x = false) :
      Step v s { s with free := upd s.free x true }
  -- app store: only on a PROT_RW page (a store under PROT_READ faults and
  -- waits for the page lock)
  | write (s : State σ) (x : σ) (n : Int) (hm : s.mode = .idle ∨ s.mode = .copy)
      (hx : s.free x = false) :
      Step v s { s with mem := upd s.mem x n, logical := upd s.logical x (some n) }
  -- compressor: unlock; mprotect(PROT_READ); relock; snapshot
  | start (s : State σ) (h : s.mode = .idle) : Step v s { s with mode := .ro, snap := s.mem }
  -- zeroFreeSlots(page_buf): one slot, bitmap read without the slab lock
  | mask (s : State σ) (x : σ) (h : s.mode = .ro) (hx : s.free x = true) :
      Step v s { s with snap := upd s.snap x 0 }
  | giveUp (s : State σ) (h : s.mode = .ro) : Step v s { s with mode := .exit }
  -- master exit: protectPages(RW) ok / fails -> remapPages(RW) (zero page)
  | wbProtect (s : State σ) (hv : v = .writeback) (h : s.mode = .exit) :
      Step v s { s with mode := .copy }
  | wbRemap (s : State σ) (hv : v = .writeback) (h : s.mode = .exit) :
      Step v s { s with mode := .copy, mem := fun _ => 0 }
  | wbCopy (s : State σ) (h : s.mode = .copy) : Step v s { s with mode := .idle, mem := s.snap }
  -- fixed exit: protectPages(RW) ok -> no copy; fails -> remap kept
  -- PROT_NONE, populate, unprotect
  | fxProtect (s : State σ) (hv : v = .fixed) (h : s.mode = .exit) :
      Step v s { s with mode := .idle }
  | fxRemap (s : State σ) (hv : v = .fixed) (h : s.mode = .exit) :
      Step v s { s with mode := .populate, mem := fun _ => 0 }
  | fxPopulate (s : State σ) (h : s.mode = .populate) :
      Step v s { s with mode := .unprot, mem := s.snap }
  | fxUnprot (s : State σ) (h : s.mode = .unprot) : Step v s { s with mode := .idle }
  -- #167 handBackSnapshotPage: protectPages(RW) ok -> idle; fails -> the page
  -- stays PROT_READ (roIdle); a later store faults and handleFault's ACTIVE
  -- case makes it writable (roFault). No copy, no remap.
  | hbProtect (s : State σ) (hv : v = .handback) (h : s.mode = .exit) :
      Step v s { s with mode := .idle }
  | hbFail (s : State σ) (hv : v = .handback) (h : s.mode = .exit) :
      Step v s { s with mode := .roIdle }
  | roFault (s : State σ) (h : s.mode = .roIdle) : Step v s { s with mode := .idle }

inductive Reachable (v : Variant) : State σ → Prop
  | init : Reachable v init
  | step {s t : State σ} : Reachable v s → Step v s t → Reachable v t

def Agree (s : State σ) (f : σ → Int) : Prop :=
  ∀ x n, s.free x = false → s.logical x = some n → f x = n

structure Inv (v : Variant) (s : State σ) : Prop where
  mem_ok  : readable s.mode = true → Agree s s.mem
  snap_ok : (s.mode = .ro ∨ s.mode = .exit ∨ s.mode = .populate ∨ s.mode = .unprot) →
              Agree s s.snap
  unprot_ok : s.mode = .unprot → s.mem = s.snap
  no_copy : v ≠ .writeback → s.mode ≠ .copy

theorem agree_alloc (s : State σ) (x : σ) (f : σ → Int) (h : Agree s f) :
    Agree { s with free := upd s.free x false, logical := upd s.logical x none } f := by
  intro y n hf hl
  simp only [upd] at hf hl
  by_cases hy : y = x
  · simp [hy] at hl
  · simp [hy] at hf hl; exact h y n hf hl

theorem agree_dealloc (s : State σ) (x : σ) (f : σ → Int) (h : Agree s f) :
    Agree { s with free := upd s.free x true } f := by
  intro y n hf hl
  simp only [upd] at hf
  by_cases hy : y = x
  · simp [hy] at hf
  · simp [hy] at hf; exact h y n hf hl

theorem agree_write (s : State σ) (x : σ) (n : Int) (h : Agree s s.mem) :
    Agree { s with mem := upd s.mem x n, logical := upd s.logical x (some n) }
      (upd s.mem x n) := by
  intro y m hf hl
  simp only [upd] at hl ⊢
  by_cases hy : y = x
  · simp [hy] at hl ⊢; exact hl
  · simp [hy] at hl ⊢; exact h y m hf hl

theorem agree_mask (s : State σ) (x : σ) (hx : s.free x = true) (h : Agree s s.snap) :
    Agree s (upd s.snap x 0) := by
  intro y n hf hl
  simp only [upd]
  by_cases hy : y = x
  · subst hy; rw [hx] at hf; cases hf
  · simp [hy]; exact h y n hf hl

theorem inv_init (v : Variant) : Inv v (init : State σ) :=
  ⟨fun _ x n hf => by simp [init] at hf, fun _ x n hf => by simp [init] at hf,
   fun h => by simp [init] at h, fun _ h => by simp [init] at h⟩

theorem inv_step (v : Variant) (hv : v ≠ .writeback) {s t : State σ} (hi : Inv v s)
    (hs : Step v s t) : Inv v t := by
  obtain ⟨hm, hsn, hu, hnc⟩ := hi
  have hnc' := hnc hv
  cases hs with
  | alloc x h =>
    exact ⟨fun r => agree_alloc s x _ (hm r), fun c => agree_alloc s x _ (hsn c), hu,
           fun _ => hnc'⟩
  | dealloc x h =>
    exact ⟨fun r => agree_dealloc s x _ (hm r), fun c => agree_dealloc s x _ (hsn c), hu,
           fun _ => hnc'⟩
  | write x n hmo hx =>
    have hidle : s.mode = .idle := by
      rcases hmo with h | h
      · exact h
      · exact absurd h hnc'
    refine ⟨fun _ => agree_write s x n (hm (by rw [hidle]; rfl)), ?_, ?_, fun _ => hnc'⟩
    · intro c; simp only at c; rw [hidle] at c; simp at c
    · intro c; simp only at c; rw [hidle] at c; simp at c
  | start h =>
    have hmem := hm (by rw [h]; rfl)
    exact ⟨fun _ => hmem, fun _ => hmem, fun c => by simp at c, fun _ c => by simp at c⟩
  | mask x h hx =>
    exact ⟨fun r => hm r, fun _ => agree_mask s x hx (hsn (Or.inl h)),
           fun c => (by simp only at c; rw [h] at c; cases c), fun _ => hnc'⟩
  | giveUp h =>
    exact ⟨fun _ => hm (by rw [h]; rfl), fun _ => hsn (Or.inl h), fun c => by simp at c,
           fun _ c => by simp at c⟩
  | wbProtect hv' h => exact absurd hv' hv
  | wbRemap hv' h => exact absurd hv' hv
  | wbCopy h => exact absurd h hnc'
  | fxProtect hv h =>
    exact ⟨fun _ => hm (by rw [h]; rfl), fun c => by simp at c, fun c => by simp at c,
           fun _ c => by simp at c⟩
  | fxRemap hv h =>
    exact ⟨fun r => by simp [readable] at r, fun _ => hsn (Or.inr (Or.inl h)),
           fun c => by simp at c, fun _ c => by simp at c⟩
  | fxPopulate h =>
    exact ⟨fun r => by simp [readable] at r, fun _ => hsn (Or.inr (Or.inr (Or.inl h))),
           fun _ => rfl, fun _ c => by simp at c⟩
  | fxUnprot h =>
    have hag := hsn (Or.inr (Or.inr (Or.inr h)))
    refine ⟨fun _ => ?_, fun c => by simp at c, fun c => by simp at c, fun _ c => by simp at c⟩
    intro y n hf hl
    show s.mem y = n
    rw [hu h]; exact hag y n hf hl
  | hbProtect hv' h =>
    exact ⟨fun _ => hm (by rw [h]; rfl), fun c => by simp at c, fun c => by simp at c,
           fun _ c => by simp at c⟩
  | hbFail hv' h =>
    exact ⟨fun _ => hm (by rw [h]; rfl), fun c => by simp at c, fun c => by simp at c,
           fun _ c => by simp at c⟩
  | roFault h =>
    exact ⟨fun _ => hm (by rw [h]; rfl), fun c => by simp at c, fun c => by simp at c,
           fun _ c => by simp at c⟩

/-- The fixed exit: an accessible page always holds every allocated, written
    slot's last store. -/
theorem safe_of (v : Variant) (hv : v ≠ .writeback) {s : State σ} (h : Reachable v s) :
    readable s.mode = true → Agree s s.mem := by
  have : Inv v s := by
    induction h with
    | init => exact inv_init v
    | step _ hs ih => exact inv_step v hv ih hs
  exact this.mem_ok

theorem fixed_safe {s : State σ} (h : Reachable .fixed s) :
    readable s.mode = true → Agree s s.mem :=
  safe_of .fixed (by decide) h

/-- The MERGED fix (#167, handBackSnapshotPage): protectPages(RW) only; if it
    fails the page stays PROT_READ and a store faults and retries. -/
theorem handback_safe {s : State σ} (h : Reachable .handback s) :
    readable s.mode = true → Agree s s.mem :=
  safe_of .handback (by decide) h

/-- Master: alloc, store 1, snapshot, give up, protect RW, the app stores 2
    (no fault), the write-back memcpy restores 1. -/
theorem writeback_violates :
    ∃ s : State Unit, Reachable .writeback s ∧ readable s.mode = true ∧ ¬ Agree s s.mem := by
  let s1 : State Unit := { (init : State Unit) with free := upd init.free () false, logical := upd init.logical () none }
  let s2 : State Unit := { s1 with mem := upd s1.mem () 1, logical := upd s1.logical () (some 1) }
  let s3 : State Unit := { s2 with mode := .ro, snap := s2.mem }
  let s4 : State Unit := { s3 with mode := .exit }
  let s5 : State Unit := { s4 with mode := .copy }
  let s6 : State Unit := { s5 with mem := upd s5.mem () 2, logical := upd s5.logical () (some 2) }
  let s7 : State Unit := { s6 with mode := .idle, mem := s6.snap }
  have r : Reachable .writeback s7 :=
    .step (.step (.step (.step (.step (.step (.step .init (Step.alloc _ () rfl))
      (Step.write _ () 1 (Or.inl rfl) rfl)) (Step.start _ rfl)) (Step.giveUp _ rfl))
      (Step.wbProtect _ rfl rfl)) (Step.write _ () 2 (Or.inr rfl) rfl)) (Step.wbCopy _ rfl)
  refine ⟨s7, r, rfl, fun hag => ?_⟩
  have h2 := hag () 2 rfl rfl
  have h1 : s7.mem () = 1 := rfl
  rw [h1] at h2
  exact absurd h2 (by decide)

end SmashNonDeferredFail

#print axioms SmashNonDeferredFail.fixed_safe
#print axioms SmashNonDeferredFail.handback_safe
#print axioms SmashNonDeferredFail.writeback_violates

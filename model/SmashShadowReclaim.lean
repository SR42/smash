/-
  Lean 4 companion to model/SmashShadowReclaim.tla.

  The default deferred-reclaim lifecycle WITH DATA, for ONE page whose slots
  range over an ARBITRARY type σ (unbounded slot count) holding ARBITRARY
  integer values, under every interleaving of app accesses (alloc / free /
  write / read / fault) with the compressor's Phase 2 and Phase B steps.

  Abstraction. The TLA+ model keeps state, protection, the page lock and the
  compressor's pc as separate variables and checks (bounded) that only the
  combinations below are reachable. Here they are folded into one `Mode`:

    active       ACTIVE, PROT_RW, unlocked
    mon          ACTIVE_MONITORING, PROT_READ (classic Phase 3), unlocked
    compressing  COMPRESSING, PROT_RW, compressor holds the lock (deferred
                 snapshot of a WRITABLE page)
    shadow       COMPRESSED_SHADOW, PROT_RW, unlocked
    bLocked      Phase B holds the lock, page still PROT_RW
    bArmed       classic: PROT_READ set;  uffd: UFFDIO_MOVE done (arena page
                 MISSING, frame in `scratch`)
    bCopied      shadowMatches' memcpy taken into `live`; zeroFreeSlots masks
                 (bMask) interleave with allocs/frees (no slab lock)
    bEarly       BUGGY orderings only: `live` copied while still writable
    compressed   COMPRESSED (classic PROT_NONE + decommit / uffd MISSING)

  Phase 2 stores an ARBITRARY blob (`p2store b`): safety below does not
  depend on the snapshot being right -- that is the point: the unprotected
  deferred snapshot is made safe by Phase B's content compare alone.

  Results:
    * `reachable_safe` (shipped uffd and classic orderings): in every
      reachable state an accessible page holds every defined slot's logical
      value (NoStaleRead / NoLostWrite), and a COMPRESSED page's blob does,
      so a later restore returns the app's last writes.
    * `classicCmpFirst_violates`, `uffdCmpFirst_violates`: comparing BEFORE
      making the page unwritable reaches a COMPRESSED page whose blob lost
      the app's last write.
  No `sorry`, no `native_decide`; `#print axioms` at the end.
-/

set_option linter.unusedSectionVars false

namespace SmashShadowReclaim

inductive Variant where
  | uffd | classic | uffdCmpFirst | classicCmpFirst
  deriving DecidableEq, Repr

def Variant.isUffd : Variant → Bool
  | .uffd | .uffdCmpFirst => true
  | _ => false

def Variant.cmpFirst : Variant → Bool
  | .uffdCmpFirst | .classicCmpFirst => true
  | _ => false

inductive Mode where
  | active | mon | compressing | shadow | bLocked | bArmed | bCopied | bEarly | compressed
  deriving DecidableEq, Repr

/-- PROT_RW and present: an app store completes without faulting. -/
def Mode.writable : Mode → Bool
  | .active | .compressing | .shadow | .bLocked | .bEarly => true
  | _ => false

/-- An app load completes without faulting (and returns `mem`). -/
def readable (v : Variant) (m : Mode) : Bool :=
  match m with
  | .active | .compressing | .shadow | .bLocked | .bEarly | .mon => true
  | .bArmed | .bCopied => !v.isUffd
  | .compressed => false

theorem writable_readable (v : Variant) (m : Mode) (h : m.writable = true) :
    readable v m = true := by
  cases m <;> simp_all [Mode.writable, readable]

structure State (σ : Type) where
  mode    : Mode
  mem     : σ → Int          -- bytes of the arena page
  blob    : σ → Int          -- decompressed blob
  live    : σ → Int          -- shadowMatches' copy
  scratch : σ → Int          -- uffd MOVE target
  free    : σ → Bool         -- span bitmap (true = free)
  logical : σ → Option Int   -- app's last write since alloc (none = undefined)

variable {σ : Type} [DecidableEq σ]

def upd {α : Type} (f : σ → α) (x : σ) (a : α) : σ → α :=
  fun y => if y = x then a else f y

def init : State σ :=
  { mode := .active, mem := fun _ => 0, blob := fun _ => 0, live := fun _ => 0,
    scratch := fun _ => 0, free := fun _ => true, logical := fun _ => none }

inductive Step (v : Variant) : State σ → State σ → Prop
  -- app (alloc/free under the slab lock, independent of page state)
  | alloc (s : State σ) (x : σ) (h : s.free x = true) :
      Step v s { s with free := upd s.free x false, logical := upd s.logical x none }
  | dealloc (s : State σ) (x : σ) (h : s.free x = false) :
      Step v s { s with free := upd s.free x true }
  | write (s : State σ) (x : σ) (n : Int) (hw : s.mode.writable = true)
      (hx : s.free x = false) :
      Step v s { s with mem := upd s.mem x n, logical := upd s.logical x (some n) }
  -- fault handler (blocking page lock; only enabled when the page is unlocked)
  | faultMon (s : State σ) (h : s.mode = .mon) : Step v s { s with mode := .active }
  | faultCompressed (s : State σ) (h : s.mode = .compressed) :
      Step v s { s with mode := .active, mem := s.blob }   -- populate-then-accessible
  -- compressor: Phase 3 (classic only) and Phase 2 (deferred)
  | p3 (s : State σ) (hv : v.isUffd = false) (h : s.mode = .active) :
      Step v s { s with mode := .mon }
  | p2start (s : State σ) (h : s.mode = .active ∨ s.mode = .mon) :
      Step v s { s with mode := .compressing }
  | p2store (s : State σ) (b : σ → Int) (h : s.mode = .compressing) :
      Step v s { s with mode := .shadow, blob := b }
  | p2fail (s : State σ) (h : s.mode = .compressing) : Step v s { s with mode := .active }
  -- Phase B, shipped orderings
  | bLock (s : State σ) (h : s.mode = .shadow) : Step v s { s with mode := .bLocked }
  | bArm (s : State σ) (hv : v.cmpFirst = false) (h : s.mode = .bLocked) :
      Step v s { s with mode := .bArmed,
                        scratch := if v.isUffd then s.mem else s.scratch,
                        mem := if v.isUffd then (fun _ => 0) else s.mem }
  | bCopy (s : State σ) (h : s.mode = .bArmed) :
      Step v s { s with mode := .bCopied, live := if v.isUffd then s.scratch else s.mem }
  | bMask (s : State σ) (x : σ) (h : s.mode = .bCopied ∨ s.mode = .bEarly)
      (hx : s.free x = true) :
      Step v s { s with live := upd s.live x 0 }
  | bMatch (s : State σ) (z : σ → Int) (h : s.mode = .bCopied) (hm : s.live = s.blob) :
      Step v s { s with mode := .compressed, mem := z }
  | bMismatch (s : State σ) (h : s.mode = .bCopied) (hm : s.live ≠ s.blob) :
      Step v s { s with mode := .active, mem := if v.isUffd then s.scratch else s.mem }
  -- Phase B, buggy orderings: copy the live page while it is still writable
  | bCopyEarly (s : State σ) (hv : v.cmpFirst = true) (h : s.mode = .bLocked) :
      Step v s { s with mode := .bEarly, live := s.mem }
  | bArmLate (s : State σ) (h : s.mode = .bEarly) :
      Step v s { s with mode := .bCopied,
                        scratch := if v.isUffd then s.mem else s.scratch,
                        mem := if v.isUffd then (fun _ => 0) else s.mem }

inductive Reachable (v : Variant) : State σ → Prop
  | init : Reachable v init
  | step {s t : State σ} : Reachable v s → Step v s t → Reachable v t

/-- f holds every defined (allocated and written) slot's logical value. -/
def Agree (s : State σ) (f : σ → Int) : Prop :=
  ∀ x n, s.free x = false → s.logical x = some n → f x = n

structure Inv (v : Variant) (s : State σ) : Prop where
  mem_ok     : readable v s.mode = true → Agree s s.mem
  blob_ok    : s.mode = .compressed → Agree s s.blob
  scratch_ok : v.isUffd = true → (s.mode = .bArmed ∨ s.mode = .bCopied) → Agree s s.scratch
  live_ok    : s.mode = .bCopied → Agree s s.live
  no_early   : v.cmpFirst = false → s.mode ≠ .bEarly

-- ── Agree is preserved by allocator steps (for any fixed buffer) ───────────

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

theorem agree_write_mem (s : State σ) (x : σ) (n : Int) (h : Agree s s.mem) :
    Agree { s with mem := upd s.mem x n, logical := upd s.logical x (some n) }
      (upd s.mem x n) := by
  intro y m hf hl
  simp only [upd] at hl ⊢
  by_cases hy : y = x
  · simp [hy] at hl ⊢; exact hl
  · simp [hy] at hl ⊢; exact h y m hf hl

theorem agree_congr (s t : State σ) (f g : σ → Int) (hfree : t.free = s.free)
    (hlog : t.logical = s.logical) (hfg : g = f) (h : Agree s f) : Agree t g := by
  intro y n hf hl; rw [hfg]; rw [hfree] at hf; rw [hlog] at hl; exact h y n hf hl

theorem agree_mask (s : State σ) (x : σ) (hx : s.free x = true) (h : Agree s s.live) :
    Agree s (upd s.live x 0) := by
  intro y n hf hl
  simp only [upd]
  by_cases hy : y = x
  · subst hy; rw [hx] at hf; cases hf
  · simp [hy]; exact h y n hf hl

-- ── Inductive step (shipped orderings) ─────────────────────────────────────

theorem inv_init (v : Variant) : Inv v (init : State σ) where
  mem_ok := fun _ x n hf => by simp [init] at hf
  blob_ok := fun c => by simp [init] at c
  scratch_ok := fun _ b => by simp [init] at b
  live_ok := fun c => by simp [init] at c
  no_early := fun _ c => by simp [init] at c

theorem inv_step (v : Variant) (hv : v.cmpFirst = false) {s t : State σ}
    (hi : Inv v s) (hs : Step v s t) : Inv v t := by
  obtain ⟨hm, hb, hsc, hl, hne⟩ := hi
  have hne' := hne hv
  cases hs with
  | alloc x h =>
    exact ⟨fun r => agree_alloc s x _ (hm r), fun c => agree_alloc s x _ (hb c),
           fun u b => agree_alloc s x _ (hsc u b), fun c => agree_alloc s x _ (hl c),
           fun _ => hne'⟩
  | dealloc x h =>
    exact ⟨fun r => agree_dealloc s x _ (hm r), fun c => agree_dealloc s x _ (hb c),
           fun u b => agree_dealloc s x _ (hsc u b), fun c => agree_dealloc s x _ (hl c),
           fun _ => hne'⟩
  | write x n hw hx =>
    refine ⟨fun _ => agree_write_mem s x n (hm (writable_readable v _ hw)), ?_, ?_, ?_,
            fun _ => hne'⟩
    · intro c; simp only at c; rw [c] at hw; simp [Mode.writable] at hw
    · intro _ b; simp only at b
      rcases b with b | b <;> rw [b] at hw <;> simp [Mode.writable] at hw
    · intro c; simp only at c; rw [c] at hw; simp [Mode.writable] at hw
  | faultMon h =>
    exact ⟨fun _ => hm (by rw [h]; rfl), fun c => by simp at c, fun _ b => by simp at b,
           fun c => by simp at c, fun _ c => by simp at c⟩
  | faultCompressed h =>
    exact ⟨fun _ => hb h, fun c => by simp at c, fun _ b => by simp at b,
           fun c => by simp at c, fun _ c => by simp at c⟩
  | p3 hv' h =>
    exact ⟨fun _ => hm (by rw [h]; rfl), fun c => by simp at c, fun _ b => by simp at b,
           fun c => by simp at c, fun _ c => by simp at c⟩
  | p2start h =>
    refine ⟨fun _ => hm ?_, fun c => by simp at c, fun _ b => by simp at b,
           fun c => by simp at c, fun _ c => by simp at c⟩
    rcases h with h | h <;> rw [h] <;> rfl
  | p2store b h =>
    exact ⟨fun _ => hm (by rw [h]; rfl), fun c => by simp at c, fun _ b => by simp at b,
           fun c => by simp at c, fun _ c => by simp at c⟩
  | p2fail h =>
    exact ⟨fun _ => hm (by rw [h]; rfl), fun c => by simp at c, fun _ b => by simp at b,
           fun c => by simp at c, fun _ c => by simp at c⟩
  | bLock h =>
    exact ⟨fun _ => hm (by rw [h]; rfl), fun c => by simp at c, fun _ b => by simp at b,
           fun c => by simp at c, fun _ c => by simp at c⟩
  | bArm hv' h =>
    have hmem : Agree s s.mem := hm (by rw [h]; rfl)
    refine ⟨?_, fun c => by simp at c, ?_, fun c => by simp at c, fun _ c => by simp at c⟩
    · intro r
      cases hu : v.isUffd
      · simp only; exact hmem
      · simp [readable, hu] at r
    · intro u _; simp only [u]; exact hmem
  | bCopy h =>
    refine ⟨?_, fun c => by simp at c, fun u _ => hsc u (Or.inl h), ?_,
            fun _ c => by simp at c⟩
    · intro r; exact hm (by rw [h]; simpa [readable] using r)
    · intro _
      cases hu : v.isUffd
      · simp only; exact hm (by rw [h]; simp [readable, hu])
      · simp only; exact hsc hu (Or.inl h)
  | bMask x h hx =>
    have hc : s.mode = .bCopied := by
      rcases h with h | h
      · exact h
      · exact absurd h hne'
    exact ⟨fun r => hm r, fun c => hb c, fun u b => hsc u b,
           fun _ => agree_mask s x hx (hl hc), fun _ => hne'⟩
  | bMatch z h hmatch =>
    refine ⟨fun r => by simp [readable] at r, ?_, fun _ b => by simp at b,
            fun c => by simp at c, fun _ c => by simp at c⟩
    intro _ y n hf hlog
    rw [← hmatch]; exact hl h y n hf hlog
  | bMismatch h hmm =>
    refine ⟨?_, fun c => by simp at c, fun _ b => by simp at b,
            fun c => by simp at c, fun _ c => by simp at c⟩
    intro _
    cases hu : v.isUffd
    · simp only; exact hm (by rw [h]; simp [readable, hu])
    · simp only; exact hsc hu (Or.inr h)
  | bCopyEarly hv' h => rw [hv] at hv'; cases hv'
  | bArmLate h => exact absurd h hne'

theorem reachable_inv (v : Variant) (hv : v.cmpFirst = false) {s : State σ}
    (h : Reachable v s) : Inv v s := by
  induction h with
  | init => exact inv_init v
  | step _ hs ih => exact inv_step v hv ih hs

/-- Headline (shipped uffd and classic Phase B): in every reachable state, an
    app load from an accessible page returns the app's last write to every
    allocated, written slot (NoStaleRead / NoLostWrite), and a COMPRESSED
    page's blob -- what the next restore installs -- does too. -/
theorem reachable_safe (v : Variant) (hv : v.cmpFirst = false) {s : State σ}
    (h : Reachable v s) :
    (readable v s.mode = true → Agree s s.mem) ∧ (s.mode = .compressed → Agree s s.blob) :=
  let i := reachable_inv v hv h
  ⟨i.mem_ok, i.blob_ok⟩

theorem uffd_safe {s : State σ} (h : Reachable .uffd s) :
    (readable .uffd s.mode = true → Agree s s.mem) ∧ (s.mode = .compressed → Agree s s.blob) :=
  reachable_safe .uffd rfl h

theorem classic_safe {s : State σ} (h : Reachable .classic s) :
    (readable .classic s.mode = true → Agree s s.mem) ∧
    (s.mode = .compressed → Agree s s.blob) :=
  reachable_safe .classic rfl h

-- ── Buggy orderings: concrete lost write (one slot, σ = Unit) ──────────────

/-- Shared prefix for the counterexamples: alloc, write 1, Phase 2 stores the
    blob [1], Phase B locks and (buggy) copies the still-writable page. -/
def sA : State Unit := { (init : State Unit) with free := upd init.free () false,
                                                  logical := upd init.logical () none }
def sB : State Unit := { sA with mem := upd sA.mem () 1, logical := upd sA.logical () (some 1) }
def sC : State Unit := { sB with mode := .compressing }
def sD : State Unit := { sC with mode := .shadow, blob := sB.mem }   -- blob = [1]
def sE : State Unit := { sD with mode := .bLocked }
def sF : State Unit := { sE with mode := .bEarly, live := sE.mem }
/-- ...the app writes 2 between the compare's copy and the arming... -/
def sG : State Unit := { sF with mem := upd sF.mem () 2, logical := upd sF.logical () (some 2) }

theorem reach_sG (v : Variant) (hv : v.cmpFirst = true) : Reachable v sG := by
  have h1 : Reachable v sA := .step .init (Step.alloc _ () rfl)
  have h2 : Reachable v sB := .step h1 (Step.write _ () 1 rfl rfl)
  have h3 : Reachable v sC := .step h2 (Step.p2start _ (Or.inl rfl))
  have h4 : Reachable v sD := .step h3 (Step.p2store _ sB.mem rfl)
  have h5 : Reachable v sE := .step h4 (Step.bLock _ rfl)
  have h6 : Reachable v sF := .step h5 (Step.bCopyEarly _ hv rfl)
  exact .step h6 (Step.write _ () 2 rfl rfl)

/-- The final step of the buggy trace: arm late, match on the stale copy,
    reclaim. The resulting COMPRESSED page's blob holds 1 where the app's
    last write was 2. -/
theorem cmpFirst_violates (v : Variant) (hv : v.cmpFirst = true) :
    ∃ s : State Unit, Reachable v s ∧ s.mode = .compressed ∧ ¬ Agree s s.blob := by
  let sH : State Unit := { sG with mode := .bCopied,
                                   scratch := if v.isUffd then sG.mem else sG.scratch,
                                   mem := if v.isUffd then (fun _ => 0) else sG.mem }
  have h7 : Reachable v sH := .step (reach_sG v hv) (Step.bArmLate _ rfl)
  have hlive : sH.live = sH.blob := rfl
  refine ⟨{ sH with mode := .compressed, mem := fun _ => 0 },
          .step h7 (Step.bMatch _ (fun _ => 0) rfl hlive), rfl, ?_⟩
  intro hag
  have := hag () 2 rfl rfl
  have h1 : sH.blob () = 1 := rfl
  rw [h1] at this
  exact absurd this (by decide)

theorem classicCmpFirst_violates :
    ∃ s : State Unit, Reachable .classicCmpFirst s ∧ s.mode = .compressed ∧ ¬ Agree s s.blob :=
  cmpFirst_violates .classicCmpFirst rfl

theorem uffdCmpFirst_violates :
    ∃ s : State Unit, Reachable .uffdCmpFirst s ∧ s.mode = .compressed ∧ ¬ Agree s s.blob :=
  cmpFirst_violates .uffdCmpFirst rfl

end SmashShadowReclaim

#print axioms SmashShadowReclaim.uffd_safe
#print axioms SmashShadowReclaim.classic_safe
#print axioms SmashShadowReclaim.classicCmpFirst_violates
#print axioms SmashShadowReclaim.uffdCmpFirst_violates

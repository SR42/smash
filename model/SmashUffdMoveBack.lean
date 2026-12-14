/-
  Lean 4 companion to model/SmashUffdMoveBack.tla.

  The uffd Phase B verify-MISMATCH error path (uffdReclaim ~4503-4518,
  reclaimBatch ~4585-4599, master 84f0bb9). After UFFDIO_MOVE out, the live
  data exists only in the scratch frame. On a compare mismatch the frame is
  MOVEd back; if that fails it is UFFDIO_COPY'd; master drops the scratch
  frame whether or not the COPY succeeded, then marks the page ACTIVE. If both
  syscalls failed, the arena page is MISSING in state ACTIVE and the next
  access zero-fills it (handleFault's ACTIVE case, uffdResolve).

  Abstraction: one page; the page lock / compressor pc / state are folded
  into `Mode` (the TLA+ model checks the combinations with separate
  variables). Syscall failures are arbitrary (no bound). Phase 2 stores an
  ARBITRARY blob.

  Results:
    * `retry_safe`, `park_safe`: for the fixed variants, in every reachable
      state the logical value lives in the present arena page, the kept
      scratch frame, or a COMPRESSED blob (DataExists), and every load from a
      present page returns the app's last store (NoDataLoss).
    * `master_violates`: concrete trace MOVE out -> mismatch -> MOVE-back
      fails -> COPY fails -> scratch dropped -> ACTIVE -> fault zero-fills ->
      present page reads 0 while the app last stored 1.
  No `sorry`, no `native_decide`; `#print axioms` at the end.
-/

namespace SmashUffdMoveBack

inductive Variant where
  | master | retry | park
  deriving DecidableEq, Repr

inductive Mode where
  | active      -- ACTIVE, unlocked
  | shadow      -- COMPRESSED_SHADOW, unlocked
  | moved       -- Phase B: MOVEd out, comparing (lock held)
  | moveback    -- mismatch: MOVE back pending
  | copy        -- MOVE back failed: UFFDIO_COPY pending
  | finish      -- releaseBlob; ACTIVE; unlock pending
  | park        -- fix "park": park pending
  | parked      -- fix "park": blob released, scratch kept, unlocked
  | compressed  -- COMPRESSED (MISSING), unlocked
  deriving DecidableEq, Repr

structure State where
  mode    : Mode
  present : Bool          -- arena page has a frame
  arena   : Int           -- value in the arena frame
  scratch : Option Int    -- scratch frame (none = dropped)
  blob    : Option Int    -- blob (none = released)
  logical : Int           -- app's last store

def init : State :=
  { mode := .active, present := true, arena := 0, scratch := none, blob := none, logical := 0 }

inductive Step (v : Variant) : State → State → Prop
  -- app
  | write (s : State) (n : Int) (h : s.present = true) :
      Step v s { s with arena := n, logical := n }
  | faultCompressed (s : State) (b : Int) (h : s.mode = .compressed)
      (hp : s.present = false) (hb : s.blob = some b) :
      Step v s { s with mode := .active, present := true, arena := b, blob := none }
  | faultParked (s : State) (x : Int) (h : s.mode = .parked) (hp : s.present = false)
      (hx : s.scratch = some x) :
      Step v s { s with mode := .active, present := true, arena := x, scratch := none }
  | faultZero (s : State) (h : s.mode = .active ∨ s.mode = .shadow)
      (hp : s.present = false) :
      Step v s { s with present := true, arena := 0 }        -- uffdResolve: ZERO page
  -- compressor
  | compress (s : State) (b : Int) (h : s.mode = .active) (hp : s.present = true) :
      Step v s { s with mode := .shadow, blob := some b }
  | bMove (s : State) (h : s.mode = .shadow) (hp : s.present = true) :
      Step v s { s with mode := .moved, scratch := some s.arena, present := false }
  | bMatch (s : State) (h : s.mode = .moved) (hm : s.scratch = s.blob) :
      Step v s { s with mode := .compressed, scratch := none }
  | bMismatch (s : State) (h : s.mode = .moved) (hm : s.scratch ≠ s.blob) :
      Step v s { s with mode := .moveback }
  | moveBackOk (s : State) (x : Int) (h : s.mode = .moveback) (hx : s.scratch = some x) :
      Step v s { s with mode := .finish, present := true, arena := x, scratch := none }
  | moveBackFail (s : State) (h : s.mode = .moveback) : Step v s { s with mode := .copy }
  | copyOk (s : State) (x : Int) (h : s.mode = .copy) (hx : s.scratch = some x) :
      Step v s { s with mode := .finish, present := true, arena := x, scratch := none }
  | copyFailMaster (s : State) (hv : v = .master) (h : s.mode = .copy) :
      Step v s { s with mode := .finish, scratch := none }    -- uffdDrop(scratch)
  | copyFailRetry (s : State) (hv : v = .retry) (h : s.mode = .copy) :
      Step v s { s with mode := .moveback }
  | copyFailPark (s : State) (hv : v = .park) (h : s.mode = .copy) :
      Step v s { s with mode := .park }
  | finish (s : State) (h : s.mode = .finish) :
      Step v s { s with mode := .active, blob := none }
  | doPark (s : State) (h : s.mode = .park) :
      Step v s { s with mode := .parked, blob := none }
  | unpark (s : State) (x : Int) (h : s.mode = .parked) (hx : s.scratch = some x) :
      Step v s { s with mode := .active, present := true, arena := x, scratch := none }

inductive Reachable (v : Variant) : State → Prop
  | init : Reachable v init
  | step {s t : State} : Reachable v s → Step v s t → Reachable v t

def holdsScratch : Mode → Bool
  | .moved | .moveback | .copy | .park | .parked => true
  | _ => false

structure Inv (s : State) : Prop where
  arena_ok   : s.present = true → s.arena = s.logical
  scratch_ok : holdsScratch s.mode = true → s.scratch = some s.logical ∧ s.present = false
  blob_ok    : s.mode = .compressed → s.blob = some s.logical ∧ s.present = false
  finish_ok  : s.mode = .finish → s.present = true
  live_ok    : s.mode = .active ∨ s.mode = .shadow → s.present = true

/-- DataExists: the logical value lives somewhere recoverable. -/
def DataExists (s : State) : Prop :=
  (s.present = true ∧ s.arena = s.logical) ∨ s.scratch = some s.logical ∨
  (s.mode = .compressed ∧ s.blob = some s.logical)

theorem inv_init : Inv init :=
  ⟨fun _ => rfl, fun h => by simp [init, holdsScratch] at h, fun h => by simp [init] at h,
   fun h => by simp [init] at h, fun _ => rfl⟩

theorem inv_step (v : Variant) (hv : v ≠ .master) {s t : State} (hi : Inv s)
    (hs : Step v s t) : Inv t := by
  obtain ⟨ha, hsc, hb, hf, hl⟩ := hi
  cases hs with
  | copyFailMaster hv' h => exact absurd hv' hv
  | faultZero h hp => exact absurd (hl h) (by rw [hp]; decide)
  | _ =>
    refine ⟨?_, ?_, ?_, ?_, ?_⟩ <;> intro hx <;>
      simp_all [holdsScratch] <;>
      first
      | (rcases hx with hx | hx <;> simp_all)
      | skip

theorem reachable_inv (v : Variant) (hv : v ≠ .master) {s : State} (h : Reachable v s) :
    Inv s := by
  induction h with
  | init => exact inv_init
  | step _ hs ih => exact inv_step v hv ih hs

theorem inv_dataExists {s : State} (hi : Inv s) : DataExists s := by
  by_cases hp : s.present = true
  · exact Or.inl ⟨hp, hi.arena_ok hp⟩
  · have hp' : s.present = false := by cases h : s.present <;> simp_all
    cases hm : s.mode with
    | active => exact absurd (hi.live_ok (Or.inl hm)) (by rw [hp']; simp)
    | shadow => exact absurd (hi.live_ok (Or.inr hm)) (by rw [hp']; simp)
    | finish => exact absurd (hi.finish_ok hm) (by rw [hp']; simp)
    | compressed => exact Or.inr (Or.inr ⟨hm, (hi.blob_ok hm).1⟩)
    | moved => exact Or.inr (Or.inl (hi.scratch_ok (by rw [hm]; rfl)).1)
    | moveback => exact Or.inr (Or.inl (hi.scratch_ok (by rw [hm]; rfl)).1)
    | copy => exact Or.inr (Or.inl (hi.scratch_ok (by rw [hm]; rfl)).1)
    | park => exact Or.inr (Or.inl (hi.scratch_ok (by rw [hm]; rfl)).1)
    | parked => exact Or.inr (Or.inl (hi.scratch_ok (by rw [hm]; rfl)).1)

/-- Fixed variants: DataExists, and every load from a present page returns
    the app's last store (NoDataLoss). -/
theorem fixed_safe (v : Variant) (hv : v ≠ .master) {s : State} (h : Reachable v s) :
    DataExists s ∧ (s.present = true → s.arena = s.logical) :=
  let i := reachable_inv v hv h
  ⟨inv_dataExists i, i.arena_ok⟩

theorem retry_safe {s : State} (h : Reachable .retry s) :
    DataExists s ∧ (s.present = true → s.arena = s.logical) :=
  fixed_safe .retry (by decide) h

theorem park_safe {s : State} (h : Reachable .park s) :
    DataExists s ∧ (s.present = true → s.arena = s.logical) :=
  fixed_safe .park (by decide) h

-- ── master: concrete data loss ─────────────────────────────────────────────

def m1 : State := { init with arena := 1, logical := 1 }                 -- app stores 1
def m2 : State := { m1 with mode := .shadow, blob := some 0 }            -- blob is stale
def m3 : State := { m2 with mode := .moved, scratch := some m2.arena, present := false }
def m4 : State := { m3 with mode := .moveback }                          -- mismatch
def m5 : State := { m4 with mode := .copy }                              -- MOVE back fails
def m6 : State := { m5 with mode := .finish, scratch := none }           -- COPY fails, drop
def m7 : State := { m6 with mode := .active, blob := none }
def m8 : State := { m7 with present := true, arena := 0 }                -- fault: ZERO page

theorem master_reaches_m8 : Reachable .master m8 :=
  .step (.step (.step (.step (.step (.step (.step (.step .init
    (Step.write _ 1 rfl))
    (Step.compress _ 0 rfl rfl))
    (Step.bMove _ rfl rfl))
    (Step.bMismatch _ rfl (by decide)))
    (Step.moveBackFail _ rfl))
    (Step.copyFailMaster _ rfl rfl))
    (Step.finish _ rfl))
    (Step.faultZero _ (Or.inl rfl) rfl)

/-- master loses the data: a present page reads 0 where the app stored 1,
    and no copy of the data exists anywhere. -/
theorem master_violates :
    ∃ s : State, Reachable .master s ∧ s.present = true ∧ s.arena ≠ s.logical :=
  ⟨m8, master_reaches_m8, rfl, by decide⟩

theorem master_m6_no_data : ¬ DataExists m6 := by
  intro h
  rcases h with ⟨hp, _⟩ | hs | ⟨hm, _⟩
  · cases hp
  · cases hs
  · cases hm

end SmashUffdMoveBack

#print axioms SmashUffdMoveBack.retry_safe
#print axioms SmashUffdMoveBack.park_safe
#print axioms SmashUffdMoveBack.master_violates
#print axioms SmashUffdMoveBack.master_m6_no_data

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


/-!
## #159's restoreScratchLocked chain (merged 36e52015)

After the mismatch the frame is MOVEd back; if that fails, rounds of
  1. UFFDIO_COPY (fills a MISSING page),
  2. pwrite(/proc/self/mem) (works only on a present page),
  3. mprotect(NONE); UFFDIO_ZEROPAGE; pwrite; mprotect(RW),
and abort() after the last round. Every syscall may fail (unbounded here, and
rounds are unbounded; `abort` may happen at any round end).

`shipped`: step 3 makes the page RW even when the ZEROPAGE succeeded and the
pwrite failed, exposing the zero page to unlocked app threads (compressor_thread.h
`if (vm::protectPages(RW)) { if (ok) break; }`). `fix`: RW only once ok.

`fix_safe`: every load from an accessible page returns the app's last store,
and the data is never lost. `shipped_violates`: a concrete trace to an
accessible page holding 0 where the app stored 1.
-/
namespace Chain159

inductive V where
  | shipped | fix
  deriving DecidableEq, Repr

inductive CM where
  | active | shadow | moved | cc | cs | p3 | p3res | p3self | p3unprot | next
  | aborted | finish | compressed
  deriving DecidableEq, Repr

/-- The compressor holds the page (lock held, frame out in `scratch`). -/
def chainMode : CM → Bool
  | .moved | .cc | .cs | .p3 | .p3res | .p3self | .p3unprot | .next | .aborted => true
  | _ => false

def step3 : CM → Bool
  | .p3res | .p3self | .p3unprot => true
  | _ => false

structure S where
  mode : CM
  present : Bool
  rw : Bool
  arena : Int
  scratch : Option Int
  blob : Option Int
  logical : Int
  ok : Bool

def init : S :=
  { mode := .active, present := true, rw := true, arena := 0, scratch := none,
    blob := none, logical := 0, ok := false }

inductive Step (v : V) : S → S → Prop
  -- app (plain stores; no page lock)
  | write (s : S) (n : Int) (hp : s.present = true) (hr : s.rw = true) :
      Step v s { s with arena := n, logical := n }
  | faultCompressed (s : S) (b : Int) (h : s.mode = .compressed) (hb : s.blob = some b) :
      Step v s { s with mode := .active, present := true, rw := true, arena := b, blob := none }
  | faultZero (s : S) (h : s.mode = .active) (hp : s.present = false) :
      Step v s { s with present := true, rw := true, arena := 0 }
  | faultUnprot (s : S) (h : s.mode = .active) (hp : s.present = true) (hr : s.rw = false) :
      Step v s { s with rw := true }
  -- compressor
  | compress (s : S) (b : Int) (h : s.mode = .active) (hp : s.present = true) (hr : s.rw = true) :
      Step v s { s with mode := .shadow, blob := some b }
  | bMove (s : S) (h : s.mode = .shadow) (hp : s.present = true) :
      Step v s { s with mode := .moved, scratch := some s.arena, present := false }
  | bMatch (s : S) (h : s.mode = .moved) (hm : s.scratch = s.blob) :
      Step v s { s with mode := .compressed, scratch := none }
  | moveBackOk (s : S) (x : Int) (h : s.mode = .moved) (hx : s.scratch = some x) :
      Step v s { s with mode := .finish, present := true, arena := x }
  | moveBackFail (s : S) (h : s.mode = .moved) : Step v s { s with mode := .cc }
  | copyOk (s : S) (x : Int) (h : s.mode = .cc) (hp : s.present = false) (hx : s.scratch = some x) :
      Step v s { s with mode := .finish, present := true, arena := x }
  | copyFail (s : S) (h : s.mode = .cc) : Step v s { s with mode := .cs }
  | selfOk (s : S) (x : Int) (h : s.mode = .cs) (hp : s.present = true) (hx : s.scratch = some x) :
      Step v s { s with mode := .finish, arena := x }
  | selfFail (s : S) (h : s.mode = .cs) : Step v s { s with mode := .p3 }
  | protNoneOk (s : S) (h : s.mode = .p3) : Step v s { s with mode := .p3res, rw := false }
  | protNoneFail (s : S) (h : s.mode = .p3) : Step v s { s with mode := .next }
  | resolveOk (s : S) (h : s.mode = .p3res) (hp : s.present = false) :
      Step v s { s with mode := .p3self, present := true, arena := 0 }
  | resolveExists (s : S) (h : s.mode = .p3res) (hp : s.present = true) :
      Step v s { s with mode := .p3self }
  | resolveFail (s : S) (h : s.mode = .p3res) : Step v s { s with mode := .p3unprot, ok := false }
  | p3selfOk (s : S) (x : Int) (h : s.mode = .p3self) (hx : s.scratch = some x) :
      Step v s { s with mode := .p3unprot, arena := x, ok := true }
  | p3selfFail (s : S) (h : s.mode = .p3self) : Step v s { s with mode := .p3unprot, ok := false }
  | unprotOk (s : S) (h : s.mode = .p3unprot) (hv : v = .fix → s.ok = true) :
      Step v s { s with rw := true, mode := if s.ok then .finish else .next }
  | unprotSkip (s : S) (h : s.mode = .p3unprot) :   -- mprotect(RW) failed, or (fix) skipped
      Step v s { s with mode := if s.ok then .finish else .next }
  | nextRound (s : S) (h : s.mode = .next) : Step v s { s with mode := .cc }
  | abort (s : S) (h : s.mode = .next) : Step v s { s with mode := .aborted }
  | finish (s : S) (h : s.mode = .finish) :
      Step v s { s with mode := .active, blob := none, scratch := none }

inductive Reachable (v : V) : S → Prop
  | init : Reachable v init
  | step {s t : S} : Reachable v s → Step v s t → Reachable v t

/-- Global: an accessible page holds the last store. Per mode: where the data
    lives, and the protection facts that make writes impossible meanwhile. -/
@[reducible] def ModeInv (s : S) : Prop :=
  match s.mode with
  | .active | .shadow | .finish => s.present = true ∧ s.arena = s.logical
  | .compressed => s.blob = some s.logical ∧ s.present = false
  | .moved => s.scratch = some s.logical ∧ s.present = false
  | .cc | .cs | .p3 | .next | .aborted =>
      s.scratch = some s.logical ∧ (s.present = false ∨ s.rw = false)
  | .p3res => s.scratch = some s.logical ∧ s.rw = false
  | .p3self => s.scratch = some s.logical ∧ s.rw = false ∧ s.present = true
  | .p3unprot => s.scratch = some s.logical ∧ s.rw = false ∧
      (s.ok = true → s.present = true ∧ s.arena = s.logical)

@[reducible] def Inv (s : S) : Prop :=
  (s.present = true → s.rw = true → s.arena = s.logical) ∧ ModeInv s

theorem inv_init : Inv init := ⟨fun _ _ => rfl, ⟨rfl, rfl⟩⟩

theorem nf {b : Bool} (h1 : b = true) (h2 : b = false) : False := by rw [h1] at h2; cases h2
theorem orNF {p r : Bool} (h : p = false ∨ r = false) (hp : p = true) (hr : r = true) : False := by
  rcases h with x | x
  · exact nf hp x
  · exact nf hr x

/-- In a compressor-held mode the page is never accessible. -/
theorem held_inacc {s : S} (hm : ModeInv s) (hp : s.present = true) (hr : s.rw = true) :
    s.mode = .active ∨ s.mode = .shadow ∨ s.mode = .finish := by
  unfold ModeInv at hm
  cases h : s.mode <;> simp only [h] at hm
  · exact Or.inl rfl
  · exact Or.inr (Or.inl rfl)
  · exact (nf hp hm.2).elim
  all_goals first
    | exact Or.inr (Or.inr rfl)
    | exact (orNF hm.2 hp hr).elim
    | exact (nf hr hm.2).elim
    | exact (nf hr hm.2.1).elim
    | exact (nf hr hm.2.1).elim
    | exact (nf hp hm.2).elim

set_option hygiene false in
macro "mi" h:ident : tactic => `(tactic| (unfold ModeInv at hm; simp only [$h:ident] at hm))

theorem inv_step {s t : S} (hi : Inv s) (hs : Step .fix s t) : Inv t := by
  obtain ⟨g, hm⟩ := hi
  cases hs with
  | write n hp hr =>
    rcases held_inacc hm hp hr with h | h | h
    · exact ⟨fun _ _ => rfl, by unfold ModeInv; rw [h]; exact ⟨hp, rfl⟩⟩
    · exact ⟨fun _ _ => rfl, by unfold ModeInv; rw [h]; exact ⟨hp, rfl⟩⟩
    · exact ⟨fun _ _ => rfl, by unfold ModeInv; rw [h]; exact ⟨hp, rfl⟩⟩
  | faultCompressed b h hb =>
    mi h
    have e : b = s.logical := by rw [hb] at hm; injection hm.1
    exact ⟨fun _ _ => e, ⟨rfl, e⟩⟩
  | faultZero h hp => mi h; exact (nf hm.1 hp).elim
  | faultUnprot h hp hr =>
    mi h; exact ⟨fun _ _ => hm.2, by unfold ModeInv; rw [h]; exact hm⟩
  | compress b h hp hr => mi h; exact ⟨g, hm⟩
  | bMove h hp =>
    mi h; exact ⟨(fun hp' => nomatch hp'), ⟨by rw [hm.2], rfl⟩⟩
  | bMatch h hmt =>
    mi h; obtain ⟨e, hpr⟩ := hm
    exact ⟨fun hp _ => (nf hp hpr).elim, ⟨by rw [← hmt]; exact e, hpr⟩⟩
  | moveBackOk x h hx =>
    mi h; rw [hx] at hm; injection hm.1 with e
    exact ⟨fun _ _ => e, ⟨rfl, e⟩⟩
  | moveBackFail h => mi h; exact ⟨g, ⟨hm.1, Or.inl hm.2⟩⟩
  | copyOk x h hp hx =>
    mi h; rw [hx] at hm; injection hm.1 with e
    exact ⟨fun _ _ => e, ⟨rfl, e⟩⟩
  | copyFail h => mi h; exact ⟨g, hm⟩
  | selfOk x h hp hx =>
    mi h; rw [hx] at hm; injection hm.1 with e
    exact ⟨fun _ _ => e, ⟨hp, e⟩⟩
  | selfFail h => mi h; exact ⟨g, hm⟩
  | protNoneOk h => mi h; exact ⟨(fun _ hr => nomatch hr), ⟨hm.1, rfl⟩⟩
  | protNoneFail h => mi h; exact ⟨g, hm⟩
  | resolveOk h hp => mi h; exact ⟨fun _ hr => (nf hr hm.2).elim, ⟨hm.1, hm.2, rfl⟩⟩
  | resolveExists h hp => mi h; exact ⟨g, ⟨hm.1, hm.2, hp⟩⟩
  | resolveFail h => mi h; exact ⟨g, ⟨hm.1, hm.2, fun hk => nomatch hk⟩⟩
  | p3selfOk x h hx =>
    mi h
    have e : x = s.logical := by rw [hx] at hm; injection hm.1
    -- p3self is reached only from p3res, which made the page present
    -- (resolveOk / resolveExists); record that in the invariant below.
    exact ⟨fun _ hr => (nf hr hm.2.1).elim, ⟨hm.1, hm.2.1, fun _ => ⟨hm.2.2, e⟩⟩⟩
  | p3selfFail h => mi h; exact ⟨g, ⟨hm.1, hm.2.1, fun hk => nomatch hk⟩⟩
  | unprotOk h hv =>
    mi h
    have hok := hv rfl
    obtain ⟨hsc, hr, hk⟩ := hm
    obtain ⟨hp, e⟩ := hk hok
    rw [hok]
    exact ⟨fun _ _ => e, ⟨hp, e⟩⟩
  | unprotSkip h =>
    mi h
    obtain ⟨hsc, hr, hk⟩ := hm
    cases hok : s.ok
    · exact ⟨fun _ r => (nf r hr).elim, ⟨hsc, Or.inr hr⟩⟩
    · obtain ⟨hp, e⟩ := hk hok
      exact ⟨fun _ r => (nf r hr).elim, ⟨hp, e⟩⟩
  | nextRound h => mi h; exact ⟨g, hm⟩
  | abort h => mi h; exact ⟨g, hm⟩
  | finish h => mi h; exact ⟨g, hm⟩

theorem reachable_inv {s : S} (h : Reachable .fix s) : Inv s := by
  induction h with
  | init => exact inv_init
  | step _ hs ih => exact inv_step ih hs

/-- The fixed chain: every load from an accessible page returns the app's
    last store; and while the compressor holds the page the data is in the
    scratch frame (abort() at worst -- never a silent zero-fill). -/
theorem fix_safe {s : S} (h : Reachable .fix s) :
    s.present = true → s.rw = true → s.arena = s.logical :=
  (reachable_inv h).1

/-- #159 as merged: MOVE back fails, COPY fails, /proc/self/mem on the MISSING
    page fails, PROT_NONE, ZEROPAGE, pwrite fails, mprotect(RW) anyway: the
    page is accessible and holds 0 where the app last stored 1. -/
theorem shipped_violates :
    ∃ s : S, Reachable .shipped s ∧ s.present = true ∧ s.rw = true ∧ s.arena ≠ s.logical := by
  let a1 : S := { init with arena := 1, logical := 1 }
  let a2 : S := { a1 with mode := .shadow, blob := some 0 }
  let a3 : S := { a2 with mode := .moved, scratch := some a2.arena, present := false }
  let a4 : S := { a3 with mode := .cc }
  let a5 : S := { a4 with mode := .cs }
  let a6 : S := { a5 with mode := .p3 }
  let a7 : S := { a6 with mode := .p3res, rw := false }
  let a8 : S := { a7 with mode := .p3self, present := true, arena := 0 }
  let a9 : S := { a8 with mode := .p3unprot, ok := false }
  let a10 : S := { a9 with rw := true, mode := if a9.ok then .finish else .next }
  have r : Reachable .shipped a10 :=
    .step (.step (.step (.step (.step (.step (.step (.step (.step (.step .init
      (Step.write _ 1 rfl rfl)) (Step.compress _ 0 rfl rfl rfl)) (Step.bMove _ rfl rfl))
      (Step.moveBackFail _ rfl)) (Step.copyFail _ rfl)) (Step.selfFail _ rfl))
      (Step.protNoneOk _ rfl)) (Step.resolveOk _ rfl rfl)) (Step.p3selfFail _ rfl))
      (Step.unprotOk _ rfl (fun h => nomatch h))
  exact ⟨a10, r, rfl, rfl, by decide⟩

end Chain159

end SmashUffdMoveBack

#print axioms SmashUffdMoveBack.retry_safe
#print axioms SmashUffdMoveBack.park_safe
#print axioms SmashUffdMoveBack.master_violates
#print axioms SmashUffdMoveBack.master_m6_no_data
#print axioms SmashUffdMoveBack.Chain159.fix_safe
#print axioms SmashUffdMoveBack.Chain159.shipped_violates

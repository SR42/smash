/-
  SmashStdioPin.lean — companion to SmashStdioPin.tla.

  A stdio call whose glibc-internal read() blocks in the kernel while the
  compressor may reclaim the FILE buffer (clangd under smash: fgets on stdin
  waiting for the next LSP request; "Transport error: Bad address").

  * `Mode.pinalloc` (the fix): allocate the buffer if the stream has none,
    pin it (pins++ and settle to writable, one step), release the pin when
    the call returns. `reachable_safe`: in every reachable state a blocked
    call's buffer is writable and no kernel copy failed.
  * `Mode.warm` (the wrappers before the fix: touch on entry, no pin) and
    `Mode.pinlazy` (pin only an existing buffer): `warm_efault` /
    `pinlazy_efault` are concrete reachable states with a failed copy.
  * `Mode.pinsys` (macOS, #186): nothing at the stdio entry point; the
    syscall guard's read$NOCANCEL / write$NOCANCEL wrapper pins the buffer
    the kernel call is handed, before the call. `reachable_safe_sys`.

  Unlike the TLA+ model, the number of calls is unbounded here.
-/
namespace SmashStdioPin

inductive Mode where | warm | pinlazy | pinalloc | pinsys
  deriving DecidableEq, Repr
inductive Buf where | none | page
  deriving DecidableEq, Repr
inductive Prot where | rw | gone
  deriving DecidableEq, Repr
inductive PC where | idle | entered | blocked
  deriving DecidableEq, Repr

structure S where
  buf : Buf
  prot : Prot
  pins : Nat
  pc : PC
  held : Bool
  efault : Bool
  deriving DecidableEq, Repr

def init : S := ⟨.none, .rw, 0, .idle, false, false⟩

inductive Step (m : Mode) : S → S → Prop where
  | entryWarm (s : S) : m = .warm → s.pc = .idle →
      Step m s { s with pc := .entered, prot := if s.buf = .page then .rw else s.prot }
  | entryLazyPin (s : S) : m = .pinlazy → s.pc = .idle → s.buf = .page →
      Step m s { s with pc := .entered, pins := s.pins + 1, prot := .rw, held := true }
  | entryLazyNone (s : S) : m = .pinlazy → s.pc = .idle → s.buf = .none →
      Step m s { s with pc := .entered }
  | entryAlloc (s : S) : m = .pinalloc → s.pc = .idle →
      Step m s { s with pc := .entered, buf := .page, pins := s.pins + 1, prot := .rw, held := true }
  | entrySys (s : S) : m = .pinsys → s.pc = .idle → Step m s { s with pc := .entered }
  | alloc (s : S) (p : Prot) : s.pc = .entered → s.buf = .none →
      Step m s { s with buf := .page, prot := p }
  | pinSys (s : S) : m = .pinsys → s.pc = .entered → s.buf = .page → s.held = false →
      Step m s { s with pins := s.pins + 1, prot := .rw, held := true }
  | block (s : S) : s.pc = .entered → s.buf = .page → (m = .pinsys → s.held = true) →
      Step m s { s with pc := .blocked }
  | copy (s : S) : s.pc = .blocked →
      Step m s { s with pc := .idle, efault := s.efault || decide (s.prot ≠ .rw),
                        pins := if s.held then s.pins - 1 else s.pins, held := false }
  | reclaim (s : S) : s.buf = .page → s.pins = 0 → s.prot = .rw → Step m s { s with prot := .gone }
  | touch (s : S) : s.buf = .page → s.prot = .gone → Step m s { s with prot := .rw }

inductive Reachable (m : Mode) : S → Prop where
  | init : Reachable m init
  | step {s t : S} : Reachable m s → Step m s t → Reachable m t

def BlockedWritable (s : S) : Prop := s.pc = .blocked → s.prot = .rw

/-- Inductive invariant of the fix. -/
def Inv (s : S) : Prop :=
  (s.pins = if s.held then 1 else 0)
  ∧ (s.held = true ↔ s.pc ≠ .idle)
  ∧ (s.held = true → s.prot = .rw ∧ s.buf = .page)
  ∧ s.efault = false

theorem inv_init : Inv init := by
  refine ⟨?_, ?_, ?_, ?_⟩ <;> simp [init]

theorem inv_step (s t : S) (h : Inv s) (hs : Step .pinalloc s t) : Inv t := by
  obtain ⟨hp, hh, hr, he⟩ := h
  cases hs with
  | entryWarm hm _ => exact absurd hm (by decide)
  | entryLazyPin hm _ _ => exact absurd hm (by decide)
  | entryLazyNone hm _ _ => exact absurd hm (by decide)
  | entrySys hm _ => exact absurd hm (by decide)
  | pinSys hm _ _ _ => exact absurd hm (by decide)
  | entryAlloc _ hpc =>
      have hnh : s.held = false := by
        cases hb : s.held
        · rfl
        · exact absurd hpc (hh.mp hb)
      simp [hnh] at hp
      exact ⟨by simp [hp], by simp, by simp, he⟩
  | alloc _ hpc hb =>
      have hheld : s.held = true := hh.mpr (by rw [hpc]; decide)
      have := (hr hheld).2
      rw [hb] at this; cases this
  | block hpc _ _ =>
      have hheld : s.held = true := hh.mpr (by rw [hpc]; decide)
      refine ⟨hp, ?_, hr, he⟩
      simp [hheld]
  | copy hpc =>
      have hheld : s.held = true := hh.mpr (by rw [hpc]; decide)
      have hw : s.prot = .rw := (hr hheld).1
      simp [hheld] at hp
      refine ⟨by simp [hheld, hp], by simp, by simp, ?_⟩
      simp [he, hw]
  | reclaim _ hz _ =>
      have hnh : s.held = false := by
        cases hb : s.held
        · rfl
        · simp [hb] at hp; rw [hp] at hz; cases hz
      refine ⟨hp, hh, ?_, he⟩
      intro h; rw [hnh] at h; cases h
  | touch _ hg =>
      have hnh : s.held = false := by
        cases hb : s.held
        · rfl
        · have := (hr hb).1; rw [hg] at this; cases this
      refine ⟨hp, hh, ?_, he⟩
      intro h; rw [hnh] at h; cases h

theorem reachable_inv {s : S} (h : Reachable .pinalloc s) : Inv s := by
  induction h with
  | init => exact inv_init
  | step _ hs ih => exact inv_step _ _ ih hs

/-- The fix: a blocked call's buffer is writable and no kernel copy fails,
    in every reachable state, for any number of calls. -/
theorem reachable_safe {s : S} (h : Reachable .pinalloc s) : BlockedWritable s ∧ s.efault = false := by
  obtain ⟨_, hh, hr, he⟩ := reachable_inv h
  refine ⟨fun hb => (hr (hh.mpr (by rw [hb]; decide))).1, he⟩

/-- Before the fix: touch on entry (allocation happens inside the call),
    block, the compressor reclaims the buffer, the data arrives: EFAULT. -/
theorem warm_efault : ∃ s, Reachable .warm s ∧ s.efault = true := by
  let s1 : S := { init with pc := .entered }
  let s2 : S := { s1 with buf := .page, prot := .rw }
  let s3 : S := { s2 with pc := .blocked }
  let s4 : S := { s3 with prot := .gone }
  let s5 : S := { s4 with pc := .idle, efault := true }
  have r1 : Reachable .warm s1 := .step .init (Step.entryWarm init rfl rfl)
  have r2 : Reachable .warm s2 := .step r1 (Step.alloc s1 .rw rfl rfl)
  have r3 : Reachable .warm s3 := .step r2 (Step.block s2 rfl rfl (fun h => absurd h (by decide)))
  have r4 : Reachable .warm s4 := .step r3 (Step.reclaim s3 rfl rfl rfl)
  have r5 : Reachable .warm s5 := .step r4 (Step.copy s4 rfl)
  exact ⟨s5, r5, rfl⟩

/-- Pinning only an existing buffer: the first call's buffer is allocated
    inside glibc on a reclaimed page and never pinned: EFAULT. -/
theorem pinlazy_efault : ∃ s, Reachable .pinlazy s ∧ s.efault = true := by
  let s1 : S := { init with pc := .entered }
  let s2 : S := { s1 with buf := .page, prot := .gone }
  let s3 : S := { s2 with pc := .blocked }
  let s4 : S := { s3 with pc := .idle, efault := true }
  have r1 : Reachable .pinlazy s1 := .step .init (Step.entryLazyNone init rfl rfl rfl)
  have r2 : Reachable .pinlazy s2 := .step r1 (Step.alloc s1 .gone rfl rfl)
  have r3 : Reachable .pinlazy s3 := .step r2 (Step.block s2 rfl rfl (fun h => absurd h (by decide)))
  have r4 : Reachable .pinlazy s4 := .step r3 (Step.copy s3 rfl)
  exact ⟨s4, r4, rfl⟩

/-- Invariant of `Mode.pinsys`: a call may be entered unpinned, but it is
    pinned before it blocks, and a pinned buffer is writable. -/
def InvSys (s : S) : Prop :=
  (s.pins = if s.held then 1 else 0)
  ∧ (s.held = true → s.pc ≠ .idle)
  ∧ (s.held = true → s.prot = .rw ∧ s.buf = .page)
  ∧ (s.pc = .blocked → s.held = true)
  ∧ s.efault = false

theorem invSys_step (s t : S) (h : InvSys s) (hs : Step .pinsys s t) : InvSys t := by
  obtain ⟨hp, hb, hr, hbl, he⟩ := h
  cases hs with
  | entryWarm hm _ => exact absurd hm (by decide)
  | entryLazyPin hm _ _ => exact absurd hm (by decide)
  | entryLazyNone hm _ _ => exact absurd hm (by decide)
  | entryAlloc hm _ => exact absurd hm (by decide)
  | entrySys _ hpc =>
      have hnh : s.held = false := by
        cases hx : s.held
        · rfl
        · exact absurd hpc (hb hx)
      refine ⟨hp, ?_, hr, ?_, he⟩
      · intro hx; rw [hnh] at hx; cases hx
      · intro hx; cases hx
  | alloc _ hpc hbuf =>
      have hnh : s.held = false := by
        cases hx : s.held
        · rfl
        · have := (hr hx).2; rw [hbuf] at this; cases this
      refine ⟨hp, hb, ?_, ?_, he⟩
      · intro hx; rw [hnh] at hx; cases hx
      · intro hx; rw [hpc] at hx; cases hx
  | pinSys _ hpc hbuf hnh =>
      simp [hnh] at hp
      refine ⟨by simp [hp], ?_, ?_, ?_, he⟩
      · intro _; rw [hpc]; decide
      · intro _; exact ⟨rfl, hbuf⟩
      · intro _; rfl
  | block _ _ hheld =>
      have hheld := hheld rfl
      refine ⟨hp, ?_, hr, ?_, he⟩
      · intro _ hx; cases hx
      · intro _; exact hheld
  | copy hpc =>
      have hheld := hbl hpc
      have hw : s.prot = .rw := (hr hheld).1
      simp [hheld] at hp
      refine ⟨by simp [hheld, hp], ?_, ?_, ?_, ?_⟩
      · intro hx; cases hx
      · intro hx; cases hx
      · intro hx; cases hx
      · simp [he, hw]
  | reclaim _ hz _ =>
      have hnh : s.held = false := by
        cases hx : s.held
        · rfl
        · simp [hx] at hp; rw [hp] at hz; cases hz
      refine ⟨hp, hb, ?_, hbl, he⟩
      intro hx; rw [hnh] at hx; cases hx
  | touch _ hg =>
      have hnh : s.held = false := by
        cases hx : s.held
        · rfl
        · have := (hr hx).1; rw [hg] at this; cases this
      refine ⟨hp, hb, ?_, hbl, he⟩
      intro hx; rw [hnh] at hx; cases hx

theorem reachable_invSys {s : S} (h : Reachable .pinsys s) : InvSys s := by
  induction h with
  | init => exact ⟨by simp [init], by simp [init], by simp [init], by simp [init], by simp [init]⟩
  | step _ hs ih => exact invSys_step _ _ ih hs

/-- macOS (#186): pinning at read$NOCANCEL / write$NOCANCEL, a blocked call's
    buffer is writable and no kernel copy fails, for any number of calls. -/
theorem reachable_safe_sys {s : S} (h : Reachable .pinsys s) : BlockedWritable s ∧ s.efault = false := by
  obtain ⟨_, _, hr, hbl, he⟩ := reachable_invSys h
  exact ⟨fun hb => (hr (hbl hb)).1, he⟩

end SmashStdioPin

#print axioms SmashStdioPin.reachable_safe
#print axioms SmashStdioPin.warm_efault
#print axioms SmashStdioPin.pinlazy_efault
#print axioms SmashStdioPin.reachable_safe_sys

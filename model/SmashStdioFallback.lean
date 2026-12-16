/-
  SmashStdioFallback.lean — companion to SmashStdioFallback.tla.

  Fail closed when smash's startup probe does not find glibc's stream
  allocation sites: the stdio wrappers then pin the stream buffer for each
  call (allocate it first, then pin), decided once at the constructors,
  before the compressor starts.

  * `reachable_safe` (Rule.fixed, the flag starting on): in every reachable
    state, for any number of calls and either probe outcome, a blocked call's
    buffer is writable and no kernel copy failed.
  * `nofallback_efault` (no fallback, master before the fix),
    `probeonly_efault` (the flag follows the probe only, ignoring a buffer
    allocated before the probe) and `lateflag_efault` (the flag starts off):
    concrete reachable states with a failed copy.
-/
namespace SmashStdioFallback

inductive Rule where | none | probeonly | fixed
  deriving DecidableEq, Repr
inductive Phase where | init | decided | running
  deriving DecidableEq, Repr
inductive Loc where | none | smash | system
  deriving DecidableEq, Repr
inductive Prot where | rw | gone
  deriving DecidableEq, Repr
inductive PC where | idle | entered | blocked
  deriving DecidableEq, Repr

structure S where
  phase : Phase
  found : Bool
  loc : Loc
  prot : Prot
  flag : Bool
  pins : Nat
  pc : PC
  held : Bool
  efault : Bool
  deriving DecidableEq, Repr

def init (found initFlag : Bool) : S := ⟨.init, found, .none, .rw, initFlag, 0, .idle, false, false⟩

/-- Where an allocation made now lands: system memory once the probe's
    sites are known (after the decision, if it found them). -/
def allocLoc (s : S) : Loc :=
  match s.phase, s.found with
  | .init, _ => .smash
  | _, true => .system
  | _, false => .smash

def decideFlag (r : Rule) (s : S) : Bool :=
  match r with
  | .none => false
  | .probeonly => !s.found
  | .fixed => !s.found || decide (s.loc = .smash)

inductive Step (r : Rule) : S → S → Prop where
  | decide (s : S) : s.phase = .init →
      Step r s { s with phase := .decided, flag := decideFlag r s }
  | start (s : S) : s.phase = .decided → Step r s { s with phase := .running }
  | entryPin (s : S) : s.pc = .idle → s.flag = true →
      Step r s { s with pc := .entered, loc := (if s.loc = .none then allocLoc s else s.loc),
                        pins := s.pins + 1, held := true, prot := .rw }
  | entryNoPin (s : S) : s.pc = .idle → s.flag = false → Step r s { s with pc := .entered }
  | alloc (s : S) (p : Prot) : s.pc = .entered → s.loc = .none → (allocLoc s = .system → p = .rw) →
      Step r s { s with loc := allocLoc s, prot := p }
  | block (s : S) : s.pc = .entered → s.loc ≠ .none → Step r s { s with pc := .blocked }
  | copy (s : S) : s.pc = .blocked →
      Step r s { s with pc := .idle, efault := s.efault || decide (s.prot ≠ .rw),
                        pins := if s.held then s.pins - 1 else s.pins, held := false }
  | reclaim (s : S) : s.phase = .running → s.loc = .smash → s.pins = 0 → s.prot = .rw →
      Step r s { s with prot := .gone }
  | touch (s : S) : s.loc = .smash → s.prot = .gone → Step r s { s with prot := .rw }

inductive Reachable (r : Rule) (found initFlag : Bool) : S → Prop where
  | init : Reachable r found initFlag (init found initFlag)
  | step {s t : S} : Reachable r found initFlag s → Step r s t → Reachable r found initFlag t

def BlockedWritable (s : S) : Prop := s.pc = .blocked → s.prot = .rw

/-- Inductive invariant of the fix. -/
structure Inv (s : S) : Prop where
  pins : s.pins = if s.held then 1 else 0
  heldBusy : s.held = true → s.pc ≠ .idle
  heldRW : s.held = true → s.prot = .rw ∧ s.loc ≠ .none
  systemRW : s.loc = .system → s.prot = .rw
  offDecided : s.flag = false → s.phase ≠ .init ∧ s.found = true
  offNotSmash : s.flag = false → s.loc ≠ .smash
  unpinnedOff : s.pc ≠ .idle → s.held = false → s.flag = false
  blockedAlloc : s.pc = .blocked → s.loc ≠ .none
  noFault : s.efault = false

theorem allocLoc_off {s : S} (h : s.phase ≠ .init ∧ s.found = true) : allocLoc s = .system := by
  obtain ⟨hp, hf⟩ := h
  unfold allocLoc
  cases hph : s.phase <;> simp_all

theorem inv_init (found : Bool) : Inv (init found true) := by
  constructor <;> simp [init]

theorem inv_step (s t : S) (h : Inv s) (hs : Step .fixed s t) : Inv t := by
  cases hs with
  | decide hph =>
      have hnb : ∀ p, s.pc = p → p ≠ .idle → s.held = true := by
        intro p hp hne
        cases hb : s.held
        · have := (h.offDecided (h.unpinnedOff (by rw [hp]; exact hne) hb)).1
          exact absurd hph this
        · rfl
      constructor
      · exact h.pins
      · exact h.heldBusy
      · exact h.heldRW
      · exact h.systemRW
      · intro hf
        simp [decideFlag] at hf
        exact ⟨by simp, hf.1⟩
      · intro hf
        simp [decideFlag] at hf
        exact hf.2
      · intro hpc hb
        have hb' : s.held = false := hb
        have := hnb _ rfl hpc
        rw [hb'] at this; cases this
      · exact h.blockedAlloc
      · exact h.noFault
  | start _ =>
      constructor
      · exact h.pins
      · exact h.heldBusy
      · exact h.heldRW
      · exact h.systemRW
      · intro hf; exact ⟨by simp, (h.offDecided hf).2⟩
      · exact h.offNotSmash
      · exact h.unpinnedOff
      · exact h.blockedAlloc
      · exact h.noFault
  | entryPin hpc hf =>
      have hnh : s.held = false := by
        cases hb : s.held
        · rfl
        · exact absurd hpc (h.heldBusy hb)
      have hp0 : s.pins = 0 := by simpa [hnh] using h.pins
      constructor
      · simp [hp0]
      · simp
      · intro _
        refine ⟨rfl, ?_⟩
        show (if s.loc = .none then allocLoc s else s.loc) ≠ .none
        by_cases hl : s.loc = .none
        · simp only [hl, ite_true]
          unfold allocLoc
          cases s.phase <;> cases s.found <;> simp
        · simp [hl]
      · intro _; rfl
      · intro hf'; simp [hf] at hf'
      · intro hf'; simp [hf] at hf'
      · intro _ hb; simp at hb
      · intro hb; simp at hb
      · exact h.noFault
  | entryNoPin hpc hf =>
      have hnh : s.held = false := by
        cases hb : s.held
        · rfl
        · exact absurd hpc (h.heldBusy hb)
      constructor
      · exact h.pins
      · intro hb; simp [hnh] at hb
      · intro hb; simp [hnh] at hb
      · exact h.systemRW
      · exact h.offDecided
      · exact h.offNotSmash
      · intro _ _; exact hf
      · intro hb; simp at hb
      · exact h.noFault
  | alloc p hpc hl hp =>
      have hnh : s.held = false := by
        cases hb : s.held
        · rfl
        · exact absurd hl (h.heldRW hb).2
      constructor
      · exact h.pins
      · exact h.heldBusy
      · intro hb; simp [hnh] at hb
      · intro hsys; exact hp hsys
      · exact h.offDecided
      · intro hf
        show allocLoc s ≠ .smash
        rw [allocLoc_off (h.offDecided hf)]; simp
      · exact h.unpinnedOff
      · intro hb; simp [hpc] at hb
      · exact h.noFault
  | block hpc hl =>
      constructor
      · exact h.pins
      · intro _; simp
      · exact h.heldRW
      · exact h.systemRW
      · exact h.offDecided
      · exact h.offNotSmash
      · intro _ hb; exact h.unpinnedOff (by rw [hpc]; simp) hb
      · intro _; exact hl
      · exact h.noFault
  | copy hpc =>
      have hw : s.prot = .rw := by
        cases hb : s.held
        · have hf := h.unpinnedOff (by rw [hpc]; simp) hb
          have hns := h.offNotSmash hf
          have hnn := h.blockedAlloc hpc
          cases hloc : s.loc
          · exact absurd hloc hnn
          · exact absurd hloc hns
          · exact h.systemRW hloc
        · exact (h.heldRW hb).1
      constructor
      · have hp := h.pins
        show (if s.held then s.pins - 1 else s.pins) = 0
        cases hb : s.held <;> simp [hb] at hp ⊢ <;> simp [hp]
      · intro hb; simp at hb
      · intro hb; simp at hb
      · exact h.systemRW
      · exact h.offDecided
      · exact h.offNotSmash
      · intro hb; simp at hb
      · intro hb; simp at hb
      · simp [h.noFault, hw]
  | reclaim _ hl hz _ =>
      have hnh : s.held = false := by
        cases hb : s.held
        · rfl
        · have := h.pins; simp [hb] at this; rw [this] at hz; cases hz
      constructor
      · exact h.pins
      · exact h.heldBusy
      · intro hb; simp [hnh] at hb
      · intro hsys; rw [hl] at hsys; cases hsys
      · exact h.offDecided
      · exact h.offNotSmash
      · exact h.unpinnedOff
      · exact h.blockedAlloc
      · exact h.noFault
  | touch _ _ =>
      constructor
      · exact h.pins
      · exact h.heldBusy
      · intro hb; exact ⟨rfl, (h.heldRW hb).2⟩
      · intro _; rfl
      · exact h.offDecided
      · exact h.offNotSmash
      · exact h.unpinnedOff
      · exact h.blockedAlloc
      · exact h.noFault

theorem reachable_inv {found : Bool} {s : S} (h : Reachable .fixed found true s) : Inv s := by
  induction h with
  | init => exact inv_init found
  | step _ hs ih => exact inv_step _ _ ih hs

/-- The fix: for either probe outcome and any number of calls, a blocked
    call's buffer is writable and no kernel copy fails. -/
theorem reachable_safe {found : Bool} {s : S} (h : Reachable .fixed found true s) :
    BlockedWritable s ∧ s.efault = false := by
  have hi := reachable_inv h
  refine ⟨fun hb => ?_, hi.noFault⟩
  cases hh : s.held
  · have hf := hi.unpinnedOff (by rw [hb]; simp) hh
    cases hloc : s.loc
    · exact absurd hloc (hi.blockedAlloc hb)
    · exact absurd hloc (hi.offNotSmash hf)
    · exact hi.systemRW hloc
  · exact (hi.heldRW hh).1

/-- No fallback (master): the probe missed, the buffer is smash memory and
    nothing pins it: EFAULT. -/
theorem nofallback_efault : ∃ s, Reachable .none false true s ∧ s.efault = true := by
  let s0 := init false true
  let s1 : S := { s0 with phase := .decided, flag := false }
  let s2 : S := { s1 with phase := .running }
  let s3 : S := { s2 with pc := .entered }
  let s4 : S := { s3 with loc := .smash, prot := .rw }
  let s5 : S := { s4 with pc := .blocked }
  let s6 : S := { s5 with prot := .gone }
  let s7 : S := { s6 with pc := .idle, efault := true }
  have r1 : Reachable .none false true s1 := .step .init (Step.decide s0 rfl)
  have r2 : Reachable .none false true s2 := .step r1 (Step.start s1 rfl)
  have r3 : Reachable .none false true s3 := .step r2 (Step.entryNoPin s2 rfl rfl)
  have r4 : Reachable .none false true s4 := .step r3 (Step.alloc s3 .rw rfl rfl (fun _ => rfl))
  have r5 : Reachable .none false true s5 := .step r4 (Step.block s4 rfl (by decide))
  have r6 : Reachable .none false true s6 := .step r5 (Step.reclaim s5 rfl rfl rfl rfl)
  have r7 : Reachable .none false true s7 := .step r6 (Step.copy s6 rfl)
  exact ⟨s7, r7, rfl⟩

/-- The flag follows the probe only: the probe found the sites, but the
    buffer was allocated (smash memory) by a call before the decision. -/
theorem probeonly_efault : ∃ s, Reachable .probeonly true true s ∧ s.efault = true := by
  let s0 := init true true
  let s1 : S := { s0 with pc := .entered, loc := .smash, pins := 1, held := true, prot := .rw }
  let s2 : S := { s1 with pc := .blocked }
  let s3 : S := { s2 with pc := .idle, pins := 0, held := false }
  let s4 : S := { s3 with phase := .decided, flag := false }
  let s5 : S := { s4 with phase := .running }
  let s6 : S := { s5 with pc := .entered }
  let s7 : S := { s6 with pc := .blocked }
  let s8 : S := { s7 with prot := .gone }
  let s9 : S := { s8 with pc := .idle, efault := true }
  have r1 : Reachable .probeonly true true s1 := .step .init (Step.entryPin s0 rfl rfl)
  have r2 : Reachable .probeonly true true s2 := .step r1 (Step.block s1 rfl (by decide))
  have r3 : Reachable .probeonly true true s3 := .step r2 (Step.copy s2 rfl)
  have r4 : Reachable .probeonly true true s4 := .step r3 (Step.decide s3 rfl)
  have r5 : Reachable .probeonly true true s5 := .step r4 (Step.start s4 rfl)
  have r6 : Reachable .probeonly true true s6 := .step r5 (Step.entryNoPin s5 rfl rfl)
  have r7 : Reachable .probeonly true true s7 := .step r6 (Step.block s6 rfl (by decide))
  have r8 : Reachable .probeonly true true s8 := .step r7 (Step.reclaim s7 rfl rfl rfl rfl)
  have r9 : Reachable .probeonly true true s9 := .step r8 (Step.copy s8 rfl)
  exact ⟨s9, r9, rfl⟩

/-- The flag starts off: a call that entered before the decision is
    unpinned and still blocked when the compressor starts. -/
theorem lateflag_efault : ∃ s, Reachable .fixed true false s ∧ s.efault = true := by
  let s0 := init true false
  let s1 : S := { s0 with pc := .entered }
  let s2 : S := { s1 with loc := .smash, prot := .rw }
  let s3 : S := { s2 with pc := .blocked }
  let s4 : S := { s3 with phase := .decided, flag := true }
  let s5 : S := { s4 with phase := .running }
  let s6 : S := { s5 with prot := .gone }
  let s7 : S := { s6 with pc := .idle, efault := true }
  have r1 : Reachable .fixed true false s1 := .step .init (Step.entryNoPin s0 rfl rfl)
  have r2 : Reachable .fixed true false s2 := .step r1 (Step.alloc s1 .rw rfl rfl (fun _ => rfl))
  have r3 : Reachable .fixed true false s3 := .step r2 (Step.block s2 rfl (by decide))
  have r4 : Reachable .fixed true false s4 := .step r3 (Step.decide s3 rfl)
  have r5 : Reachable .fixed true false s5 := .step r4 (Step.start s4 rfl)
  have r6 : Reachable .fixed true false s6 := .step r5 (Step.reclaim s5 rfl rfl rfl rfl)
  have r7 : Reachable .fixed true false s7 := .step r6 (Step.copy s6 rfl)
  exact ⟨s7, r7, rfl⟩

end SmashStdioFallback

#print axioms SmashStdioFallback.reachable_safe
#print axioms SmashStdioFallback.nofallback_efault
#print axioms SmashStdioFallback.probeonly_efault
#print axioms SmashStdioFallback.lateflag_efault

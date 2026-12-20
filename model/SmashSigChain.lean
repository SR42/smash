/-
  Lean 4 formalization of the chaining between smash's SIGSEGV/SIGBUS handler
  and a HotSpot-like application handler (companion to model/SmashSigChain.tla;
  code in src/vm/fault_handler.h, src/linux_syscall_wrappers.cpp,
  src/smash_heap.cpp).

  The application installs its handler once (before the fault); smash's
  compressor tick may take the signal back at any time (ensureInstalled); one
  fault is delivered: a smash fault, an app-owned fault, or one neither owns.
  It is handled as a stack of handler frames (head = innermost call); a frame
  that returns to the faulting instruction makes it re-execute.

    • `Cfg.virt`   the sigaction interposer records the app's handler as the
                   one smash chains to and reports SIG_DFL (the disposition
                   without smash) as the old one (the fix). Off: the app is
                   told smash's handler is the old one (master).
    • `Cfg.cb`     the chain-cycle breaker: smash re-entered from inside its
                   own chained call takes the default action.
    • `Cfg.bypass` the app installs behind the interposer (raw syscall).
    • `Cfg.linux`  dieOfFault masks and returns (process dies at the
                   re-executed instruction) vs terminates at once (macOS).
    • `Cfg.ft`     the app goes to its fatal path after a chained call
                   returns (HotSpot returns instead).

  Results:
    • `fixed_safe`   — virt, no bypass, any cb / linux / ft, MaxDepth ≥ 2:
                       every reachable state is Faithful (each fault ends as
                       it would without smash: smash and app-owned faults
                       served, an unowned fault reaches the app's fatal path
                       if it installed a handler, else the process dies of
                       the signal) and never cycles.
    • `cb_noCycle`   — with the cycle breaker and MaxDepth ≥ 4, no reachable
                       state cycles, for any virt / bypass / linux / ft and
                       any interleaving of the take-back (covers apps that
                       bypass the interposer).
    • `master_violates_faithful` — master: install, crash before the
                       take-back: the process dies of SIGSEGV, no crash report.
    • `master_cycles` — master: after the take-back an unowned fault cycles.
-/

namespace SmashSigChain

inductive H where
  | smash | app
  deriving DecidableEq, Repr

inductive K where
  | none | smash | appown | unowned
  deriving DecidableEq, Repr

inductive Out where
  | none | served | report | sigdie | cycle
  deriving DecidableEq, Repr

structure Cfg where
  virt : Bool
  cb : Bool
  bypass : Bool
  linux : Bool
  ft : Bool
  maxDepth : Nat
  maxRefault : Nat

structure St where
  installed : Bool
  kernel : H        -- the handler the kernel runs first
  smashOld : Bool   -- smash chains to the app (false: SIG_DFL)
  appOld : Bool     -- the app chains to smash (false: SIG_DFL)
  fault : K
  stack : List H
  ret : Bool        -- the head frame resumes after its callee returned
  doomed : Bool     -- signal blocked in the interrupted context (Linux dieOfFault)
  refaults : Nat
  out : Out
  deriving DecidableEq, Repr

def init : St :=
  { installed := false, kernel := .smash, smashOld := false, appOld := false, fault := .none,
    stack := [], ret := false, doomed := false, refaults := 0, out := .none }

def installF (c : Cfg) (s : St) : St :=
  if c.virt && !c.bypass then { s with installed := true, smashOld := true, appOld := false }
  else { s with installed := true, appOld := (s.kernel == .smash), kernel := .app }

def push (c : Cfg) (s : St) (x : H) : St :=
  if c.maxDepth ≤ s.stack.length then { s with out := .cycle } else { s with stack := x :: s.stack }

def die (c : Cfg) (s : St) : St :=
  if c.linux then { s with doomed := true, stack := s.stack.tail, ret := true }
  else { s with out := .sigdie }

def stepF (c : Cfg) (s : St) (h : H) (rest : List H) : St :=
  match h with
  | .smash =>
    if s.fault = .smash then { s with out := .served }
    else if c.cb && rest.contains .smash then die c s
    else if s.smashOld then push c s .app
    else die c s
  | .app =>
    if s.fault = .appown then { s with out := .served }
    else if s.appOld then push c s .smash
    else { s with out := .report }

def resumeF (c : Cfg) (s : St) (h : H) (rest : List H) : St :=
  if h = .app && c.ft then { s with out := .report } else { s with stack := rest }

def refaultF (c : Cfg) (s : St) : St :=
  if s.doomed then { s with out := .sigdie }
  else if c.maxRefault ≤ s.refaults then { s with out := .cycle }
  else { s with refaults := s.refaults + 1, stack := [s.kernel], ret := false }

inductive Step (c : Cfg) : St → St → Prop where
  | install (s : St) : s.installed = false → s.fault = .none → Step c s (installF c s)
  | takeBack (s : St) : s.kernel = .app → s.out = .none →
      Step c s { s with kernel := .smash, smashOld := true }
  | deliver (s : St) (k : K) : s.fault = .none → k ≠ .none → (k = .appown → s.installed = true) →
      Step c s { s with fault := k, stack := [s.kernel] }
  | step (s : St) (h : H) (rest : List H) : s.out = .none → s.fault ≠ .none → s.ret = false →
      s.stack = h :: rest → Step c s (stepF c s h rest)
  | resume (s : St) (h : H) (rest : List H) : s.out = .none → s.ret = true →
      s.stack = h :: rest → Step c s (resumeF c s h rest)
  | refault (s : St) : s.out = .none → s.ret = true → s.stack = [] → Step c s (refaultF c s)

inductive Reach (c : Cfg) : St → Prop where
  | init : Reach c init
  | step {s s' : St} : Reach c s → Step c s s' → Reach c s'

def expected (s : St) : Out :=
  match s.fault with
  | .smash => .served
  | .appown => .served
  | .unowned => if s.installed then .report else .sigdie
  | .none => if s.installed then .report else .sigdie

def Faithful (s : St) : Prop := s.out ≠ .none → s.out = expected s
def NoCycle (s : St) : Prop := s.out ≠ .cycle

/-! ### The fix: virtual disposition, sigaction path -/

def InvF (s : St) : Prop :=
  s.kernel = .smash ∧ s.appOld = false ∧ s.smashOld = s.installed ∧ s.refaults = 0 ∧
  (s.fault = .none → s.stack = [] ∧ s.ret = false ∧ s.out = .none) ∧
  (s.out = .none → s.ret = false → s.fault ≠ .none →
    (s.stack = [.smash] ∧ (s.fault = .appown → s.installed = true)) ∨
    (s.stack = [.app, .smash] ∧ s.installed = true ∧ s.fault ≠ .smash)) ∧
  (s.out = .none → s.ret = true →
    s.stack = [] ∧ s.doomed = true ∧ s.installed = false ∧ s.fault = .unowned) ∧
  (s.out ≠ .none → s.out = expected s)

theorem invF_init : InvF init := by
  refine ⟨rfl, rfl, rfl, rfl, ?_, ?_, ?_, ?_⟩ <;> simp [init]

theorem invF_step {c : Cfg} (hv : c.virt = true) (hb : c.bypass = false) (hd : 2 ≤ c.maxDepth)
    {s s' : St} (h : InvF s) (hs : Step c s s') : InvF s' := by
  obtain ⟨hk, ha, hso, hr, hnone, hfresh, hret, hout⟩ := h
  cases hs with
  | install hi hf =>
    obtain ⟨hst, hrt, ho⟩ := hnone hf
    simp only [installF, hv, hb, Bool.not_false, Bool.and_self, ite_true]
    refine ⟨hk, rfl, rfl, hr, ?_, ?_, ?_, ?_⟩ <;> simp_all
  | takeBack hka _ => rw [hk] at hka; cases hka
  | deliver k hf hk0 hka =>
    obtain ⟨hst, hrt, ho⟩ := hnone hf
    refine ⟨hk, ha, hso, hr, ?_, ?_, ?_, ?_⟩
    · intro e; exact absurd e hk0
    · intro _ _ _; left; simp [hk]; exact hka
    · intro _ e; simp_all
    · intro e; simp_all
  | step x rest ho hf hrt hst =>
    rcases hfresh ho hrt hf with ⟨hst1, happ⟩ | ⟨hst2, hins, hns⟩
    · rw [hst] at hst1; injection hst1 with hx hrest; subst hx; subst hrest
      by_cases hfs : s.fault = .smash
      · simp only [stepF, hfs, ite_true]
        refine ⟨hk, ha, hso, hr, ?_, ?_, ?_, ?_⟩ <;> simp_all [expected]
      · cases hins : s.installed
        · -- not installed: smashOld = false, die
          have hfu : s.fault = .unowned := by
            cases e : s.fault <;> simp_all
          simp only [stepF, hfs, ite_false, List.contains_nil, Bool.and_false, Bool.false_eq_true,
            hso, hins, die]
          cases hl : c.linux
          · simp only [Bool.false_eq_true, ite_false]
            refine ⟨hk, ha, by simp_all, hr, ?_, ?_, ?_, ?_⟩ <;> simp_all [expected]
          · simp only [ite_true]
            refine ⟨hk, ha, by simp_all, hr, ?_, ?_, ?_, ?_⟩ <;> simp_all
        · simp only [stepF, hfs, ite_false, List.contains_nil, Bool.and_false, Bool.false_eq_true,
            hso, hins, ite_true, push, hst, List.length_singleton]
          have : ¬ c.maxDepth ≤ 1 := Nat.not_le.mpr (Nat.lt_of_lt_of_le (by decide) hd)
          simp only [this, ite_false]
          refine ⟨hk, ha, by simp_all, hr, ?_, ?_, ?_, ?_⟩ <;> simp_all
    · rw [hst] at hst2; injection hst2 with hx hrest; subst hx; subst hrest
      simp only [stepF, ha, Bool.false_eq_true, ite_false]
      by_cases hfa : s.fault = .appown
      · simp only [hfa, ite_true]
        refine ⟨hk, rfl, hso, hr, ?_, ?_, ?_, ?_⟩ <;> simp_all [expected]
      · simp only [hfa, ite_false]
        have hfu : s.fault = .unowned := by
          cases e : s.fault <;> simp_all
        refine ⟨hk, rfl, hso, hr, ?_, ?_, ?_, ?_⟩ <;> simp_all [expected]
  | resume x rest ho hrt hst =>
    obtain ⟨hst0, _, _, _⟩ := hret ho hrt
    rw [hst] at hst0; cases hst0
  | refault ho hrt hst =>
    obtain ⟨_, hdm, hins, hfu⟩ := hret ho hrt
    simp only [refaultF, hdm, ite_true]
    refine ⟨hk, ha, hso, hr, ?_, ?_, ?_, ?_⟩ <;> simp_all [expected]

theorem reach_invF {c : Cfg} (hv : c.virt = true) (hb : c.bypass = false) (hd : 2 ≤ c.maxDepth)
    {s : St} (h : Reach c s) : InvF s := by
  induction h with
  | init => exact invF_init
  | step _ hs ih => exact invF_step hv hb hd ih hs

/-- The fix, an app that installs through sigaction: every fault ends as it
    would without smash, and nothing cycles. -/
theorem fixed_safe {c : Cfg} (hv : c.virt = true) (hb : c.bypass = false) (hd : 2 ≤ c.maxDepth)
    {s : St} (h : Reach c s) : Faithful s ∧ NoCycle s := by
  have hi := reach_invF hv hb hd h
  have hout := hi.2.2.2.2.2.2.2
  refine ⟨hout, ?_⟩
  intro e
  have := hout (by rw [e]; decide)
  rw [e] at this
  unfold expected at this
  split at this <;> (try split at this) <;> cases this

/-! ### The cycle breaker bounds every chain (any install path) -/

/-- Stacks (head = innermost) a fresh handler frame can be on top of. -/
def Sf : List (List H) :=
  [[.smash], [.app], [.app, .smash], [.smash, .app], [.smash, .app, .smash], [.app, .smash, .app],
   [.smash, .app, .smash, .app]]
/-- Stacks left after a dieOfFault pop and the resume pops below it. -/
def Sr : List (List H) :=
  [[], [.app], [.app, .smash], [.smash], [.app, .smash, .app], [.smash, .app]]

def InvB (s : St) : Prop :=
  s.out ≠ .cycle ∧ (s.ret = true → s.doomed = true) ∧
  (s.fault = .none → s.stack = [] ∧ s.ret = false ∧ s.out = .none) ∧
  (s.out = .none → s.ret = false → s.fault ≠ .none → s.stack ∈ Sf) ∧
  (s.out = .none → s.ret = true → s.stack ∈ Sr)

theorem lt_md {c : Cfg} (hd : 4 ≤ c.maxDepth) {k : Nat} (hk : k < 4) (h : c.maxDepth ≤ k) : False :=
  Nat.not_le.mpr (Nat.lt_of_lt_of_le hk hd) h

theorem invB_init : InvB init := by
  refine ⟨?_, ?_, ?_, ?_, ?_⟩ <;> simp [init]

theorem invB_step {c : Cfg} (hcb : c.cb = true) (hd : 4 ≤ c.maxDepth)
    {s s' : St} (h : InvB s) (hs : Step c s s') : InvB s' := by
  obtain ⟨hnc, hrd, hnone, hfresh, hret⟩ := h
  cases hs with
  | install hi hf =>
    obtain ⟨hst, hrt, ho⟩ := hnone hf
    unfold installF
    split <;> refine ⟨?_, ?_, ?_, ?_, ?_⟩ <;> simp_all
  | takeBack _ _ =>
    refine ⟨?_, ?_, ?_, ?_, ?_⟩ <;> simp_all
  | deliver k hf hk0 _ =>
    obtain ⟨hst, hrt, ho⟩ := hnone hf
    refine ⟨?_, ?_, ?_, ?_, ?_⟩
    · simp_all
    · simp_all
    · intro e; exact absurd e hk0
    · intro _ _ _; cases hkk : s.kernel <;> simp [Sf]
    · intro _ e; simp_all
  | step x rest ho hf hrt hst =>
    have hm := hfresh ho hrt hf
    rw [hst] at hm
    simp only [Sf, List.mem_cons, List.mem_nil_iff, or_false] at hm
    rcases hm with e | e | e | e | e | e | e <;> cases e <;>
      (unfold stepF push die; simp only [hcb, hst, List.length_cons, List.length_nil,
        List.contains_cons, List.contains_nil, Bool.true_and, beq_self_eq_true, Bool.or_true,
        Bool.or_false, ite_true] ) <;>
      (repeat' split) <;> (try (exfalso; apply lt_md hd _ ‹c.maxDepth ≤ _›; decide)) <;>
      refine ⟨?_, ?_, ?_, ?_, ?_⟩ <;> simp_all [Sf, Sr]
  | resume x rest ho hrt hst =>
    have hm := hret ho hrt
    rw [hst] at hm
    simp only [Sr, List.mem_cons, List.mem_nil_iff, or_false] at hm
    unfold resumeF
    rcases hm with e | e | e | e | e | e <;> cases e <;>
      (repeat' split) <;> refine ⟨?_, ?_, ?_, ?_, ?_⟩ <;> simp_all [Sr]
  | refault ho hrt hst =>
    have hdm := hrd hrt
    simp only [refaultF, hdm, ite_true]
    refine ⟨?_, ?_, ?_, ?_, ?_⟩ <;> simp_all

/-- With the cycle breaker, no fault handling cycles, whatever the install
    path (sigaction or behind the interposer) and the take-back timing. -/
theorem cb_noCycle {c : Cfg} (hcb : c.cb = true) (hd : 4 ≤ c.maxDepth) {s : St}
    (h : Reach c s) : NoCycle s := by
  have : InvB s := by
    induction h with
    | init => exact invB_init
    | step _ hs ih => exact invB_step hcb hd ih hs
  exact this.1

/-! ### Master -/

def master : Cfg :=
  { virt := false, cb := false, bypass := false, linux := true, ft := false, maxDepth := 6,
    maxRefault := 2 }

/-- Master, crash before the take-back (the JVM's delay-0 run): app -> smash
    (SIG_DFL) -> the process dies of SIGSEGV; the app's fatal path (hs_err)
    never runs. -/
theorem master_violates_faithful : ∃ s, Reach master s ∧ ¬ Faithful s := by
  let s1 := installF master init
  let s2 : St := { s1 with fault := .unowned, stack := [s1.kernel] }
  let s3 := stepF master s2 .app []
  let s4 := stepF master s3 .smash [.app]
  let s5 := resumeF master s4 .app []
  let s6 := refaultF master s5
  have r1 : Reach master s1 := Reach.step Reach.init (Step.install init rfl rfl)
  have r2 : Reach master s2 := Reach.step r1 (Step.deliver s1 .unowned rfl (by decide) (by decide))
  have r3 : Reach master s3 := Reach.step r2 (Step.step s2 .app [] rfl (by decide) rfl rfl)
  have r4 : Reach master s4 := Reach.step r3 (Step.step s3 .smash [.app] rfl (by decide) rfl rfl)
  have r5 : Reach master s5 := Reach.step r4 (Step.resume s4 .app [] rfl rfl rfl)
  have r6 : Reach master s6 := Reach.step r5 (Step.refault s5 rfl rfl rfl)
  refine ⟨s6, r6, ?_⟩
  intro hf
  have := hf (by decide)
  revert this
  decide

/-- Master, crash after the take-back (the JVM's delay-5 run): smash -> app
    -> smash -> app ... until the depth bound. -/
theorem master_cycles : ∃ s, Reach master s ∧ s.out = .cycle := by
  let s1 := installF master init
  let s2 : St := { s1 with kernel := .smash, smashOld := true }
  let s3 : St := { s2 with fault := .unowned, stack := [s2.kernel] }
  let s4 := stepF master s3 .smash []
  let s5 := stepF master s4 .app [.smash]
  let s6 := stepF master s5 .smash [.app, .smash]
  let s7 := stepF master s6 .app [.smash, .app, .smash]
  let s8 := stepF master s7 .smash [.app, .smash, .app, .smash]
  let s9 := stepF master s8 .app [.smash, .app, .smash, .app, .smash]
  have r1 : Reach master s1 := Reach.step Reach.init (Step.install init rfl rfl)
  have r2 : Reach master s2 := Reach.step r1 (Step.takeBack s1 rfl rfl)
  have r3 : Reach master s3 := Reach.step r2 (Step.deliver s2 .unowned rfl (by decide) (by decide))
  have r4 : Reach master s4 := Reach.step r3 (Step.step s3 .smash [] rfl (by decide) rfl rfl)
  have r5 : Reach master s5 := Reach.step r4 (Step.step s4 .app [.smash] rfl (by decide) rfl rfl)
  have r6 : Reach master s6 :=
    Reach.step r5 (Step.step s5 .smash [.app, .smash] rfl (by decide) rfl rfl)
  have r7 : Reach master s7 :=
    Reach.step r6 (Step.step s6 .app [.smash, .app, .smash] rfl (by decide) rfl rfl)
  have r8 : Reach master s8 :=
    Reach.step r7 (Step.step s7 .smash [.app, .smash, .app, .smash] rfl (by decide) rfl rfl)
  have r9 : Reach master s9 :=
    Reach.step r8 (Step.step s8 .app [.smash, .app, .smash, .app, .smash] rfl (by decide) rfl rfl)
  exact ⟨s9, r9, rfl⟩

end SmashSigChain

#print axioms SmashSigChain.fixed_safe
#print axioms SmashSigChain.cb_noCycle
#print axioms SmashSigChain.master_violates_faithful
#print axioms SmashSigChain.master_cycles

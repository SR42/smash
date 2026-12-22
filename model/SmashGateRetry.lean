/-
  Lean 4 companion to model/SmashGateRetry.tla.

  An effect on an external uffd page (uffdCopy / uffdMove /
  zeroFillObservedLocked, compressor_thread.h) runs in a shared section of
  rm_gate_. While a discard event on ext_uffd_ is unread its ioctl fails
  EAGAIN; the reader needs the gate exclusively to read the event. EAGAIN:
  leave the section and retry, unless the thread was in a section before the
  effect began (then give up: the reader could never get in).

    master: that test (gateNested()) is asked inside the effect's own
            section, where it is always true: every EAGAIN gives up.
    fixed:  it is asked before the section.
    nonest: never give up.

  Abstraction: one discard (the TLA+ model has two), an app fault restoring a
  compressed page (give up: re-fault), the compressor's reclaim MOVE back
  (give up: the restoreScratchLocked fallback, MaxRound COPY rounds that fail
  the same way, then abort()), and a thread whose effect is nested in an
  outer section of its own. `holders` counts the gate's shared holders (the
  TLA+ model's `gsh`); `mmc` (the kernel's
  mmap_changing) is 1 while the discard's event is queued or read but the
  madvise has not returned.

  Results (no `sorry`; `#print axioms` at the end):
    * `fixed_safe`:      fixed, every reachable state: the MOVE back never
                         aborts, and a restored page holds the blob.
    * `fixed_no_stuck`:  fixed, every reachable state is final or has a
                         successor (no deadlock: a retry always ends).
    * `master_app_safe`: master, the fault-path give-up is benign: a restored
                         page holds the blob.
    * `master_aborts`:   master reaches abort() (the reader is slower than
                         the fallback's rounds).
    * `nonest_stuck`:    nonest reaches a state with no successor that is not
                         final (the nested retry keeps the reader out).
-/

namespace SmashGateRetry

inductive Variant where
  | master | fixed | nonest
  deriving DecidableEq, Repr

inductive DPc where | idle | queued | woken | done deriving DecidableEq, Repr
inductive RPc where | idle | want deriving DecidableEq, Repr
inductive APc where | enter | eff | wait | done deriving DecidableEq, Repr
inductive MPc where | enter | eff | wait | fbenter | fbeff | done | aborted deriving DecidableEq, Repr
inductive NPc where | outer | inner | nwait | leave | done deriving DecidableEq, Repr

def MaxRound : Nat := 3

structure S where
  d : DPc
  r : RPc
  gw : Bool
  a : APc
  aval : Nat
  m : MPc
  round : Nat
  n : NPc
  ndepth : Nat
  deriving DecidableEq, Repr

def mmc (s : S) : Nat := if s.d = .queued ∨ s.d = .woken then 1 else 0

def init : S :=
  { d := .idle, r := .idle, gw := false, a := .enter, aval := 0,
    m := .enter, round := 0, n := .outer, ndepth := 0 }

/-- Shared holders of the gate (rm_gate_'s reader count): every actor in a
    section. The TLA+ model keeps it as a counter, `gsh`. -/
def holders (s : S) : Nat :=
  (if s.a = .eff then 1 else 0) + (if s.m = .eff ∨ s.m = .fbeff then 1 else 0) +
  (if s.n = .inner ∨ s.n = .nwait ∨ s.n = .leave then 1 else 0)

/-- EAGAIN in a section: give up? `before`: in a section before the effect. -/
def giveUp : Variant → Bool → Bool
  | .master, _ => true
  | .fixed, b => b
  | .nonest, _ => false

inductive Step (v : Variant) : S → S → Prop
  | dBegin (s : S) (h : s.d = .idle) : Step v s { s with d := .queued }
  | dReturn (s : S) (h : s.d = .woken) : Step v s { s with d := .done }
  | rWant (s : S) (h : s.r = .idle) (hq : s.d = .queued) : Step v s { s with r := .want, gw := true }
  | rRead (s : S) (h : s.r = .want) (hg : holders s = 0) :
      Step v s { s with d := if s.d = .queued then .woken else s.d, r := .idle, gw := false }
  | aEnter (s : S) (h : s.a = .enter) (hg : s.gw = false) : Step v s { s with a := .eff }
  | aOk (s : S) (h : s.a = .eff) (hm : mmc s = 0) : Step v s { s with a := .done, aval := 1 }
  | aAgain (s : S) (h : s.a = .eff) (hm : mmc s ≠ 0) :
      Step v s { s with a := if giveUp v false then .enter else .wait }
  | aWait (s : S) (h : s.a = .wait) (hm : mmc s = 0) : Step v s { s with a := .enter }
  | mEnter (s : S) (h : s.m = .enter) (hg : s.gw = false) : Step v s { s with m := .eff }
  | mOk (s : S) (h : s.m = .eff) (hm : mmc s = 0) : Step v s { s with m := .done }
  | mAgain (s : S) (h : s.m = .eff) (hm : mmc s ≠ 0) :
      Step v s { s with m := if giveUp v false then .fbenter else .wait }
  | mWait (s : S) (h : s.m = .wait) (hm : mmc s = 0) : Step v s { s with m := .enter }
  | fbEnter (s : S) (h : s.m = .fbenter) (hg : s.gw = false) : Step v s { s with m := .fbeff }
  | fbOk (s : S) (h : s.m = .fbeff) (hm : mmc s = 0) : Step v s { s with m := .done }
  | fbAgain (s : S) (h : s.m = .fbeff) (hm : mmc s ≠ 0) :
      Step v s { s with m := if s.round + 1 ≥ MaxRound then .aborted else .fbenter,
                        round := s.round + 1 }
  | nOuter (s : S) (h : s.n = .outer) (hg : s.gw = false) :
      Step v s { s with n := .inner, ndepth := 1 }
  | nOk (s : S) (h : s.n = .inner) (hm : mmc s = 0) : Step v s { s with n := .leave }
  | nAgain (s : S) (h : s.n = .inner) (hm : mmc s ≠ 0) :
      Step v s { s with n := if giveUp v (decide (s.ndepth > 0)) then .leave else .nwait }
  | nWait (s : S) (h : s.n = .nwait) (hm : mmc s = 0) : Step v s { s with n := .inner }
  | nLeave (s : S) (h : s.n = .leave) : Step v s { s with n := .done, ndepth := 0 }

inductive Reachable (v : Variant) : S → Prop
  | init : Reachable v init
  | step {s t : S} : Reachable v s → Step v s t → Reachable v t

def Final (s : S) : Prop := s.d = .done ∧ s.a = .done ∧ (s.m = .done ∨ s.m = .aborted) ∧ s.n = .done


/-- The inductive invariant of the fixed protocol. -/
structure Inv (s : S) : Prop where
  noFb    : s.m ≠ .fbenter ∧ s.m ≠ .fbeff ∧ s.m ≠ .aborted
  appData : s.a = .done → s.aval = 1
  noNWait : s.n ≠ .nwait
  depth   : s.n = .inner → s.ndepth = 1
  gwWant  : s.gw = true ↔ s.r = .want
  wantQ   : s.r = .want → s.d = .queued

theorem inv_init : Inv init := by
  refine ⟨⟨?_, ?_, ?_⟩, ?_, ?_, ?_, ?_, ?_⟩ <;> simp [init]

theorem inv_step {s t : S} (hi : Inv s) (hs : Step .fixed s t) : Inv t := by
  obtain ⟨⟨f1, f2, f3⟩, ad, nw, dp, gq, wq⟩ := hi
  cases hs with
  | dBegin h =>
    refine ⟨⟨f1, f2, f3⟩, ad, nw, dp, gq, ?_⟩
    intro hr; have := wq hr; simp_all
  | dReturn h =>
    refine ⟨⟨f1, f2, f3⟩, ad, nw, dp, gq, ?_⟩
    intro hr; have := wq hr; simp_all
  | rWant h hq =>
    exact ⟨⟨f1, f2, f3⟩, ad, nw, dp, by simp, fun _ => hq⟩
  | rRead h hg =>
    exact ⟨⟨f1, f2, f3⟩, ad, nw, dp, by simp, fun hr => nomatch hr⟩
  | aEnter h hg =>
    refine ⟨⟨f1, f2, f3⟩, (fun hh => nomatch hh), nw, dp, gq, wq⟩
  | aOk h hm =>
    refine ⟨⟨f1, f2, f3⟩, (fun _ => rfl), nw, dp, gq, wq⟩
  | aAgain h hm =>
    refine ⟨⟨f1, f2, f3⟩, (fun hh => by simp [giveUp] at hh), nw, dp, gq, wq⟩
  | aWait h hm =>
    refine ⟨⟨f1, f2, f3⟩, (fun hh => nomatch hh), nw, dp, gq, wq⟩
  | mEnter h hg =>
    refine ⟨⟨by simp, by simp, by simp⟩, ad, nw, dp, gq, wq⟩
  | mOk h hm =>
    refine ⟨⟨by simp, by simp, by simp⟩, ad, nw, dp, gq, wq⟩
  | mAgain h hm =>
    refine ⟨⟨by simp [giveUp], by simp [giveUp], by simp [giveUp]⟩, ad, nw, dp, gq, wq⟩
  | mWait h hm =>
    refine ⟨⟨by simp, by simp, by simp⟩, ad, nw, dp, gq, wq⟩
  | fbEnter h => exact absurd h f1
  | fbOk h => exact absurd h f2
  | fbAgain h => exact absurd h f2
  | nOuter h hg =>
    refine ⟨⟨f1, f2, f3⟩, ad, by simp, (fun _ => rfl), gq, wq⟩
  | nOk h hm =>
    refine ⟨⟨f1, f2, f3⟩, ad, by simp, (fun hh => nomatch hh), gq, wq⟩
  | nAgain h hm =>
    have hd := dp h
    refine ⟨⟨f1, f2, f3⟩, ad, by simp [giveUp, hd], (fun hh => by simp [giveUp, hd] at hh), gq, wq⟩
  | nWait h => exact absurd h nw
  | nLeave h =>
    refine ⟨⟨f1, f2, f3⟩, ad, by simp, (fun hh => nomatch hh), gq, wq⟩

theorem reachable_inv {s : S} (h : Reachable .fixed s) : Inv s := by
  induction h with
  | init => exact inv_init
  | step _ hs ih => exact inv_step ih hs

/-- Fixed: the MOVE back never aborts; a restored page holds the blob. -/
theorem fixed_safe {s : S} (h : Reachable .fixed s) :
    s.m ≠ .aborted ∧ (s.a = .done → s.aval = 1) :=
  let i := reachable_inv h
  ⟨i.noFb.2.2, i.appData⟩

/-- Fixed: no deadlock. Every reachable state is final or can step. -/
theorem fixed_no_stuck {s : S} (h : Reachable .fixed s) : Final s ∨ ∃ t, Step .fixed s t := by
  obtain ⟨⟨f1, f2, f3⟩, _, nw, _, gq, wq⟩ := reachable_inv h
  -- a holder can always leave its section
  cases ha : s.a
  case eff =>
    right
    by_cases hm : mmc s = 0
    · exact ⟨_, .aOk s ha hm⟩
    · exact ⟨_, .aAgain s ha hm⟩
  all_goals
  cases hm : s.m
  case eff =>
    right
    by_cases hc : mmc s = 0
    · exact ⟨_, .mOk s hm hc⟩
    · exact ⟨_, .mAgain s hm hc⟩
  case fbenter => exact absurd hm f1
  case fbeff => exact absurd hm f2
  case aborted => exact absurd hm f3
  all_goals
  cases hn : s.n
  case inner =>
    right
    by_cases hc : mmc s = 0
    · exact ⟨_, .nOk s hn hc⟩
    · exact ⟨_, .nAgain s hn hc⟩
  case leave => exact Or.inr ⟨_, .nLeave s hn⟩
  case nwait => exact absurd hn nw
  all_goals
  -- no holder left: gsh = 0
  have hg0 : holders s = 0 := by simp [holders, ha, hm, hn]
  cases hd : s.d
  case idle => exact Or.inr ⟨_, .dBegin s hd⟩
  case woken => exact Or.inr ⟨_, .dReturn s hd⟩
  case queued =>
    right
    cases hr : s.r
    · exact ⟨_, .rWant s hr hd⟩
    · exact ⟨_, .rRead s hr hg0⟩
  all_goals
  -- the discard is done: mmc = 0, the reader idle, the gate open
  have hmc : mmc s = 0 := by simp [mmc, hd]
  have hgw : s.gw = false := by
    cases hw : s.gw
    · rfl
    · have := wq (gq.mp hw); rw [hd] at this; exact nomatch this
  first
  | exact Or.inr ⟨_, .aEnter s ha hgw⟩
  | exact Or.inr ⟨_, .aWait s ha hmc⟩
  | exact Or.inr ⟨_, .mEnter s hm hgw⟩
  | exact Or.inr ⟨_, .mWait s hm hmc⟩
  | exact Or.inr ⟨_, .nOuter s hn hgw⟩
  | exact Or.inl ⟨hd, ha, Or.inl hm, hn⟩

/-- Master: the fault-path give-up is benign (a restored page holds the blob). -/
theorem master_app_safe {s : S} (h : Reachable .master s) : s.a = .done → s.aval = 1 := by
  induction h with
  | init => intro hh; exact nomatch hh
  | step _ hs ih =>
    cases hs <;> simp_all [giveUp]

/-- Master: the discard's event is queued; the MOVE back meets EAGAIN, gives
    up, and its fallback's three COPY rounds do too before the reader reads:
    abort(). -/
theorem master_aborts : ∃ s : S, Reachable .master s ∧ s.m = .aborted := by
  let s1 : S := { init with d := .queued }
  let s2 : S := { s1 with m := .eff }
  let s3 : S := { s2 with m := if giveUp .master false then .fbenter else .wait }
  let s4 : S := { s3 with m := .fbeff }
  let s5 : S := { s4 with m := if s4.round + 1 ≥ MaxRound then .aborted else .fbenter,
                          round := s4.round + 1 }
  let s6 : S := { s5 with m := .fbeff }
  let s7 : S := { s6 with m := if s6.round + 1 ≥ MaxRound then .aborted else .fbenter,
                          round := s6.round + 1 }
  let s8 : S := { s7 with m := .fbeff }
  let s9 : S := { s8 with m := if s8.round + 1 ≥ MaxRound then .aborted else .fbenter,
                          round := s8.round + 1 }
  have r : Reachable .master s9 :=
    .step (.step (.step (.step (.step (.step (.step (.step (.step .init
      (Step.dBegin _ rfl)) (Step.mEnter s1 rfl rfl)) (Step.mAgain s2 rfl (by decide)))
      (Step.fbEnter s3 rfl rfl)) (Step.fbAgain s4 rfl (by decide)))
      (Step.fbEnter s5 rfl rfl)) (Step.fbAgain s6 rfl (by decide)))
      (Step.fbEnter s7 rfl rfl)) (Step.fbAgain s8 rfl (by decide))
  exact ⟨s9, r, rfl⟩

/-- Nonest: the nested thread enters its outer section, the discard's event
    is queued, the reader wants the gate, the nested effect meets EAGAIN and
    waits (in its outer section). Nothing can move: deadlock. -/
theorem nonest_stuck : ∃ s : S, Reachable .nonest s ∧ ¬ Final s ∧ ∀ t, ¬ Step .nonest s t := by
  let s1 : S := { init with n := .inner, ndepth := 1 }
  let s2 : S := { s1 with d := .queued }
  let s3 : S := { s2 with r := .want, gw := true }
  let s4 : S := { s3 with n := if giveUp .nonest (decide (s3.ndepth > 0)) then .leave else .nwait }
  have r : Reachable .nonest s4 :=
    .step (.step (.step (.step .init (Step.nOuter _ rfl rfl)) (Step.dBegin s1 rfl))
      (Step.rWant s2 rfl rfl)) (Step.nAgain s3 rfl (by decide))
  refine ⟨s4, r, (fun ⟨hd, _⟩ => nomatch hd), ?_⟩
  intro t ht
  cases ht <;> simp_all [s4, s3, s2, s1, init, giveUp, mmc, holders]

end SmashGateRetry

#print axioms SmashGateRetry.fixed_safe
#print axioms SmashGateRetry.fixed_no_stuck
#print axioms SmashGateRetry.master_app_safe
#print axioms SmashGateRetry.master_aborts
#print axioms SmashGateRetry.nonest_stuck

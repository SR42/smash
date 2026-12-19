/-
  Lean 4 formalization of where smash's fault-handler frame lands (companion
  to model/SmashSmallStackFault.tla; code in src/vm/fault_handler.h
  altStackWanted / installThreadAltStack, the SA_ONSTACK sigactions, and
  SmashHeap::threadInit).

  A fault's signal frame, and smash's handler on top of it, go on the
  thread's alternate stack iff the handler is SA_ONSTACK and the thread has
  one; otherwise on the stack the thread runs on. On a small coroutine /
  fiber / goroutine stack (no guard page) that frame overwrites the memory
  below it.

  The system is `ι → Th` for ANY thread type ι. One step lets any set of
  threads each take one local step (threadInit, register an app alternate
  stack, disable it if allowed, swapcontext, fault) and leaves the others
  unchanged: this includes every interleaving of any number of threads.

  Results:
    • `fixed_safe` — fixed altStackWanted, SMASH_ALTSTACK not 0, the app
      never disables its alternate stack: in every reachable state no
      thread's handler frame is on a small stack, for every platform and
      SMASH_TRACK_EXTERNAL value (inductive invariant `Good`).
    • `master_te0_linux_corrupts`, `master_macos_corrupts` — master's
      altStackWanted at TE=0 on Linux and with TE unset on macOS reaches a
      frame on a small stack (one thread: init, swapcontext, fault).
    • `nofix_corrupts` (SMASH_ALTSTACK=0), `appdisable_corrupts` (the app
      disables the alternate stack): the fix does not cover these.
-/

namespace SmashSmallStackFault

inductive Mode where | master | fixed deriving DecidableEq, Repr
inductive Plat where | linux | macos deriving DecidableEq, Repr
/-- An environment variable: unset, "0", "1". -/
inductive EnvV where | unset | zero | one deriving DecidableEq, Repr
inductive Alt where | none | smash | app deriving DecidableEq, Repr
inductive Sp where | own | small deriving DecidableEq, Repr
/-- Where the last handler frame landed. -/
inductive Loc where | nil | alt | own | small deriving DecidableEq, Repr

structure Env where
  mode : Mode
  plat : Plat
  te   : EnvV
  ae   : EnvV
  appMayDisable : Bool

/-- master, SMASH_ALTSTACK unset: on Linux iff SMASH_TRACK_EXTERNAL != 0,
    on macOS iff SMASH_TRACK_EXTERNAL = 1. -/
def masterAuto : Plat → EnvV → Bool
  | .linux, .unset => true
  | .linux, .zero  => false
  | .linux, .one   => true
  | .macos, .unset => false
  | .macos, .zero  => false
  | .macos, .one   => true

/-- altStackWanted(): master 8b7c7371 vs. the fix. -/
def wanted (e : Env) : Bool :=
  match e.mode, e.ae with
  | .master, .one   => true
  | .master, .zero  => false
  | .master, .unset => masterAuto e.plat e.te
  | .fixed,  .zero  => false
  | .fixed,  .unset => true
  | .fixed,  .one   => true

def hasAlt : Alt → Bool
  | .none  => false
  | .smash => true
  | .app   => true

def spLoc : Sp → Loc
  | .own   => .own
  | .small => .small

structure Th where
  started : Bool
  alt     : Alt
  sp      : Sp
  frame   : Loc

def Th.init : Th := { started := false, alt := .none, sp := .own, frame := .nil }

/-- One thread's step. The handler is SA_ONSTACK iff `wanted e`. -/
inductive Local (e : Env) : Th → Th → Prop where
  | threadInit {t : Th} : t.started = false →
      Local e t { t with started := true,
                         alt := if wanted e && !hasAlt t.alt then .smash else t.alt }
  | appAlt {t : Th} : t.started = true → Local e t { t with alt := .app }
  | appDisable {t : Th} : e.appMayDisable = true → t.started = true →
      Local e t { t with alt := .none }
  | switch {t : Th} {s : Sp} : t.started = true → Local e t { t with sp := s }
  | fault {t : Th} : t.started = true →
      Local e t { t with frame := if wanted e && hasAlt t.alt then .alt else spLoc t.sp }

abbrev Sys (ι : Type) := ι → Th

/-- Any set of threads steps; the rest are unchanged. -/
def Step {ι : Type} (e : Env) (s s' : Sys ι) : Prop :=
  ∀ u, s' u = s u ∨ Local e (s u) (s' u)

inductive Reachable {ι : Type} (e : Env) : Sys ι → Prop where
  | init : Reachable e (fun _ => Th.init)
  | step {s s' : Sys ι} : Reachable e s → Step e s s' → Reachable e s'

-- ── Fixed: inductive invariant ──────────────────────────────────────────────

def Good (t : Th) : Prop :=
  (t.started = true → hasAlt t.alt = true) ∧ t.frame ≠ .small

theorem fixed_wanted (e : Env) (hm : e.mode = .fixed) (ha : e.ae ≠ .zero) :
    wanted e = true := by
  cases e with
  | mk mode plat te ae d =>
    cases hm
    cases ae with
    | zero => exact absurd rfl ha
    | unset => rfl
    | one => rfl

theorem good_init : Good Th.init :=
  ⟨fun h => absurd h (by decide), by decide⟩

theorem good_local (e : Env) (hw : wanted e = true) (hd : e.appMayDisable = false)
    (t t' : Th) (hg : Good t) (hl : Local e t t') : Good t' := by
  obtain ⟨ha, hf⟩ := hg
  cases hl with
  | threadInit _ =>
    refine ⟨fun _ => ?_, hf⟩
    show hasAlt (if wanted e && !hasAlt t.alt then Alt.smash else t.alt) = true
    rw [hw]
    cases hx : t.alt with
    | none => rfl
    | smash => rfl
    | app => rfl
  | appAlt _ => exact ⟨fun _ => rfl, hf⟩
  | appDisable hd' _ => rw [hd] at hd'; exact absurd hd' (by decide)
  | switch hs => exact ⟨fun _ => ha hs, hf⟩
  | fault hs =>
    refine ⟨fun _ => ha hs, ?_⟩
    show (if wanted e && hasAlt t.alt then Loc.alt else spLoc t.sp) ≠ Loc.small
    rw [hw, ha hs]
    show Loc.alt ≠ Loc.small
    decide

theorem reachable_good {ι : Type} (e : Env) (hw : wanted e = true)
    (hd : e.appMayDisable = false) (s : Sys ι) (h : Reachable e s) :
    ∀ u, Good (s u) := by
  induction h with
  | init => intro _; exact good_init
  | step _ hs ih =>
    intro u
    rcases hs u with heq | hl
    · rw [heq]; exact ih u
    · exact good_local e hw hd _ _ (ih u) hl

/-- The fix: no handler frame on a small stack, any number of threads, any
    platform and SMASH_TRACK_EXTERNAL value; every started thread has an
    alternate stack and the handler is SA_ONSTACK. -/
theorem fixed_safe {ι : Type} (e : Env) (hm : e.mode = .fixed) (ha : e.ae ≠ .zero)
    (hd : e.appMayDisable = false) (s : Sys ι) (h : Reachable e s) :
    ∀ u, (s u).frame ≠ .small ∧
      ((s u).started = true → wanted e = true ∧ hasAlt (s u).alt = true) := by
  have hw := fixed_wanted e hm ha
  intro u
  obtain ⟨hg1, hg2⟩ := reachable_good e hw hd s h u
  exact ⟨hg2, fun hs => ⟨hw, hg1 hs⟩⟩

-- ── Unwanted altstack: one thread reaches a frame on a small stack ──────────

/-- With `wanted e = false`, one thread (ι = Unit): threadInit, swapcontext
    onto a small stack, fault. -/
theorem unwanted_corrupts (e : Env) (hw : wanted e = false) :
    ∃ s : Sys Unit, Reachable e s ∧ (s ()).frame = .small := by
  let t1 : Th := { Th.init with started := true }
  let t2 : Th := { t1 with sp := .small }
  let t3 : Th := { t2 with frame := .small }
  have l1 : Local e Th.init t1 := by
    have h := Local.threadInit (e := e) (t := Th.init) rfl
    rw [hw] at h
    exact h
  have l2 : Local e t1 t2 := Local.switch (s := .small) rfl
  have l3 : Local e t2 t3 := by
    have h := Local.fault (e := e) (t := t2) rfl
    rw [hw] at h
    exact h
  have r1 : Reachable e (fun _ : Unit => t1) := .step .init (fun _ => Or.inr l1)
  have r2 : Reachable e (fun _ : Unit => t2) := .step r1 (fun _ => Or.inr l2)
  exact ⟨_, .step r2 (fun _ => Or.inr l3), rfl⟩

def masterTe0Linux : Env := ⟨.master, .linux, .zero, .unset, false⟩
def masterMacos : Env := ⟨.master, .macos, .unset, .unset, false⟩

/-- master, Linux, SMASH_TRACK_EXTERNAL=0 (go-ycsb's config). -/
theorem master_te0_linux_corrupts :
    ∃ s : Sys Unit, Reachable masterTe0Linux s ∧ (s ()).frame = .small :=
  unwanted_corrupts _ rfl

/-- master, macOS default (TE unset). -/
theorem master_macos_corrupts :
    ∃ s : Sys Unit, Reachable masterMacos s ∧ (s ()).frame = .small :=
  unwanted_corrupts _ rfl

/-- The fix with SMASH_ALTSTACK=0 (the negative test), any platform / TE. -/
theorem nofix_corrupts (p : Plat) (te : EnvV) (d : Bool) :
    ∃ s : Sys Unit, Reachable ⟨.fixed, p, te, .zero, d⟩ s ∧ (s ()).frame = .small :=
  unwanted_corrupts _ rfl

/-- Residual: the fix, but the app disables its alternate stack. -/
theorem appdisable_corrupts (p : Plat) (te : EnvV) :
    ∃ s : Sys Unit, Reachable ⟨.fixed, p, te, .unset, true⟩ s ∧ (s ()).frame = .small := by
  let e : Env := ⟨.fixed, p, te, .unset, true⟩
  let t1 : Th := { Th.init with started := true, alt := .smash }
  let t2 : Th := { t1 with alt := .none }
  let t3 : Th := { t2 with sp := .small }
  let t4 : Th := { t3 with frame := .small }
  have l1 : Local e Th.init t1 := Local.threadInit (t := Th.init) rfl
  have l2 : Local e t1 t2 := Local.appDisable rfl rfl
  have l3 : Local e t2 t3 := Local.switch (s := .small) rfl
  have l4 : Local e t3 t4 := Local.fault (t := t3) rfl
  have r1 : Reachable e (fun _ : Unit => t1) := .step .init (fun _ => Or.inr l1)
  have r2 : Reachable e (fun _ : Unit => t2) := .step r1 (fun _ => Or.inr l2)
  have r3 : Reachable e (fun _ : Unit => t3) := .step r2 (fun _ => Or.inr l3)
  exact ⟨_, .step r3 (fun _ => Or.inr l4), rfl⟩

end SmashSmallStackFault

#print axioms SmashSmallStackFault.good_local
#print axioms SmashSmallStackFault.fixed_safe
#print axioms SmashSmallStackFault.master_te0_linux_corrupts
#print axioms SmashSmallStackFault.master_macos_corrupts
#print axioms SmashSmallStackFault.nofix_corrupts
#print axioms SmashSmallStackFault.appdisable_corrupts

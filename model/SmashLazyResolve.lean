/-
  Lean 4 formalization of SMASH_LAZY_RESOLVE's recursion guard (companion to
  model/SmashLazyResolve.tla; code in src/linux_syscall_wrappers.cpp).

  A wrapper's first call resolves the real libc function with dlsym. A guard
  skips resolution when dlsym re-enters a wrapper on the same thread; a
  skipped resolution makes the call fail (ENOSYS).

  Two threads (`Bool`: false / true), each making its first call to its own
  wrapper. Thread t: check -> (guard clear: set it, resolving -> resolve:
  store, clear, done) | (guard set: fail, done).

    • per-thread guard (fixed): thread t reads and writes guard t.
    • global guard (pre-fix): both threads read and write guard false.

  Results:
    • `reachable_safe` — with per-thread guards no top-level call fails, in
      every reachable state (inductive invariant `Inv`).
    • `buggy_fails`    — with the global guard a reachable state has thread
      true's call failed.
-/

namespace SmashLazyResolve

inductive Pc where
  | check | resolving | done
  deriving DecidableEq, Repr

open Pc

structure St where
  pc       : Bool → Pc
  resolved : Bool → Bool
  guard    : Bool → Bool
  failed   : Bool → Bool

def init : St :=
  { pc := fun _ => check, resolved := fun _ => false, guard := fun _ => false, failed := fun _ => false }

def upd {α : Type} (f : Bool → α) (t : Bool) (v : α) : Bool → α := fun u => if u = t then v else f u

/-- The guard thread t uses: its own (per-thread) or thread false's (global). -/
def gOf (perThread : Bool) (t : Bool) : Bool := if perThread then t else false

def checkT (pt : Bool) (t : Bool) (s : St) : St :=
  if s.pc t = check then
    if s.resolved t then { s with pc := upd s.pc t done }
    else if s.guard (gOf pt t) then { s with failed := upd s.failed t true, pc := upd s.pc t done }
    else { s with guard := upd s.guard (gOf pt t) true, pc := upd s.pc t resolving }
  else s

def resolveT (pt : Bool) (t : Bool) (s : St) : St :=
  if s.pc t = resolving then
    { s with resolved := upd s.resolved t true, guard := upd s.guard (gOf pt t) false, pc := upd s.pc t done }
  else s

inductive Step (pt : Bool) : St → St → Prop where
  | check (t : Bool) (s : St) : Step pt s (checkT pt t s)
  | resolve (t : Bool) (s : St) : Step pt s (resolveT pt t s)

inductive Reach (pt : Bool) : St → Prop where
  | init : Reach pt init
  | step {s s' : St} : Reach pt s → Step pt s s' → Reach pt s'

/-- Per-thread: a thread's guard is set exactly while it resolves, and no call failed. -/
def Inv (s : St) : Prop := ∀ t, (s.guard t = true ↔ s.pc t = resolving) ∧ s.failed t = false

theorem guard_false_of_check {s : St} {u : Bool} (h : s.guard u = true ↔ s.pc u = resolving)
    (hpc : s.pc u = check) : s.guard u = false := by
  cases hg : s.guard u
  · rfl
  · have := h.mp hg; rw [hpc] at this; cases this

theorem inv_init : Inv init := by
  intro t; simp [init]

theorem inv_step {s s' : St} (h : Inv s) (hs : Step true s s') : Inv s' := by
  cases hs with
  | check t =>
    intro u
    have ht := h t
    have hu := h u
    unfold checkT
    by_cases hpc : s.pc t = check
    · simp only [hpc, ite_true]
      by_cases hr : s.resolved t = true
      · simp only [hr, ite_true]
        by_cases e : u = t
        · subst e; simp [upd, hu.2]; exact guard_false_of_check hu.1 hpc
        · simp [upd, e, hu.1, hu.2]
      · simp only [hr, Bool.false_eq_true, ite_false, gOf, ite_true]
        have hg : s.guard t = false := by
          cases hgt : s.guard t
          · rfl
          · have := ht.1.mp hgt; rw [hpc] at this; cases this
        simp only [hg, Bool.false_eq_true, ite_false]
        by_cases e : u = t
        · subst e; simp [upd, hu.2]
        · simp [upd, e, hu.1, hu.2]
    · simp only [hpc, ite_false]; exact hu
  | resolve t =>
    intro u
    have hu := h u
    unfold resolveT
    by_cases hpc : s.pc t = resolving
    · simp only [hpc, ite_true, gOf, ite_true]
      by_cases e : u = t
      · subst e; simp [upd, hu.2]
      · simp [upd, e, hu.1, hu.2]
    · simp only [hpc, ite_false]; exact hu

theorem reachable_inv {s : St} (h : Reach true s) : Inv s := by
  induction h with
  | init => exact inv_init
  | step _ hs ih => exact inv_step ih hs

/-- With per-thread guards, no top-level call ever fails. -/
theorem reachable_safe {s : St} (h : Reach true s) : ∀ t, s.failed t = false :=
  fun t => ((reachable_inv h) t).2

/-- With the global guard: thread false starts resolving, thread true's first
    call then sees the guard and fails. -/
theorem buggy_fails : ∃ s, Reach false s ∧ s.failed true = true := by
  let s1 := checkT false false init
  let s2 := checkT false true s1
  refine ⟨s2, Reach.step (Reach.step Reach.init (Step.check false init)) (Step.check true s1), ?_⟩
  simp [s2, s1, checkT, init, upd, gOf]

end SmashLazyResolve

#print axioms SmashLazyResolve.reachable_safe
#print axioms SmashLazyResolve.buggy_fails

/-
  SmashHandlerMask.lean — companion to SmashHandlerMask.tla.

  The mask a signal handler runs with vs. faults on compressed pages. One
  application thread, an arbitrary page type `P` (any number of pages), any
  number of asynchronous signals, unbounded nesting of handler frames.
  SIGSEGV/SIGBUS are one signal (`segv`); every asynchronous signal is `urg`.

  Frames above the application code (head = innermost):
    urg sv           the app's asynchronous handler
    smash sv p pc    smash's fault handler for page p (pc: lock | restore)
    chain sv         smash declined a foreign fault and chains
    segvh sv         the app's own SIGSEGV handler
  `sv` is the mask restored on return.

  Config: the three halves of the fix (`sigactionFix`: the sigaction wrapper
  strips segv from an app's sa_mask; `faultMaskFix`: smash's handler blocks
  every async signal; `chainMask`: enterChainedMask) and the app's choices
  (`appSegv`/`appUrg`: the async handler's sa_mask as requested; `nodefer`;
  `segvhUrg`: the app SIGSEGV handler's sa_mask has urg).

  * `fixed_safe`: with all three fixes, for ANY app choices, every reachable
    state is alive, never self-deadlocked, and no async handler runs above
    a smash frame (smash's frame is only ever the innermost one).
  * `chain_entry_kernel`: with the fix, a chained SIGSEGV handler starts with
    the kernel's mask minus segv.
  * Witnesses: `samask_dies` (no sigaction wrapper, Go's full sa_mask),
    `master_nested_dies` (neither fix: the async handler runs inside smash's
    restore and faults with segv blocked: the go-ycsb classic core),
    `nested_hangs` and `nested_inside` (wrapper only: the nested handler
    touches the half-restored page and smash spins on its own lock),
    `nochain_mask` (no enterChainedMask: the chained handler keeps smash's
    full mask).
-/
namespace SmashHandlerMask

structure Mask where
  segv : Bool
  urg : Bool
  deriving DecidableEq, Repr

inductive Prot where | rw | none
  deriving DecidableEq, Repr
inductive SPc where | lock | restore
  deriving DecidableEq, Repr

inductive Frame (P : Type) where
  | urg (sv : Mask)
  | smash (sv : Mask) (p : P) (pc : SPc)
  | chain (sv : Mask)
  | segvh (sv : Mask)

structure Cfg where
  sigactionFix : Bool
  faultMaskFix : Bool
  chainMask : Bool
  appSegv : Bool
  appUrg : Bool
  nodefer : Bool
  segvhUrg : Bool

structure S (P : Type) where
  prot : P → Prot
  lock : P → Bool
  stack : List (Frame P)
  blocked : Mask
  pending : Bool
  dead : Bool
  hung : Bool

set_option linter.unusedSectionVars false

variable {P : Type} [DecidableEq P]

def upd {α : Type} (f : P → α) (p : P) (v : α) : P → α := fun q => if q = p then v else f q

def Frame.saved : Frame P → Mask
  | .urg sv => sv | .smash sv _ _ => sv | .chain sv => sv | .segvh sv => sv
def Frame.isSmash : Frame P → Bool
  | .urg _ => false | .smash _ _ _ => true | .chain _ => false | .segvh _ => false
def Frame.isUrg : Frame P → Bool
  | .urg _ => true | .smash _ _ _ => false | .chain _ => false | .segvh _ => false
/-- application code runs on top of this stack -/
def appCode : List (Frame P) → Bool
  | [] => true | .urg _ :: _ => true | .segvh _ :: _ => true
  | .smash _ _ _ :: _ => false | .chain _ :: _ => false

/-- mask while the app's async handler runs -/
def deliverMask (c : Cfg) (b : Mask) : Mask :=
  ⟨b.segv || (c.appSegv && !c.sigactionFix), b.urg || c.appUrg || !c.nodefer⟩
/-- mask while smash's handler runs (SA_NODEFER: segv never added) -/
def smashMask (c : Cfg) (b : Mask) : Mask := ⟨b.segv, b.urg || c.faultMaskFix⟩
/-- the kernel's mask for the chained handler, minus segv -/
def kernelMask (c : Cfg) (sv : Mask) : Mask := ⟨false, sv.urg || c.segvhUrg⟩
def chainEntryMask (c : Cfg) (sv b : Mask) : Mask :=
  if c.chainMask && c.faultMaskFix then kernelMask c sv else b

def init : S P := ⟨fun _ => .rw, fun _ => false, [], ⟨false, false⟩, false, false, false⟩

inductive Step (c : Cfg) : S P → S P → Prop where
  | compress (s : S P) (p : P) : s.prot p = .rw → s.lock p = false →
      Step c s { s with prot := upd s.prot p .none }
  | send (s : S P) : Step c s { s with pending := true }
  /-- the app's sigprocmask (base frame); the existing wrapper strips segv -/
  | sigmask (s : S P) (u : Bool) : s.dead = false → s.hung = false → s.stack = [] →
      Step c s { s with blocked := ⟨s.blocked.segv, u⟩ }
  | deliver (s : S P) : s.dead = false → s.hung = false → s.pending = true →
      s.blocked.urg = false →
      Step c s { s with pending := false, stack := .urg s.blocked :: s.stack,
                        blocked := deliverMask c s.blocked }
  | faultDie (s : S P) (p : P) : s.dead = false → s.hung = false → appCode s.stack = true →
      s.prot p = .none → s.blocked.segv = true → Step c s { s with dead := true }
  | faultEnter (s : S P) (p : P) : s.dead = false → s.hung = false → appCode s.stack = true →
      s.prot p = .none → s.blocked.segv = false →
      Step c s { s with stack := .smash s.blocked p .lock :: s.stack,
                        blocked := smashMask c s.blocked }
  | foreignDie (s : S P) : s.dead = false → s.hung = false → appCode s.stack = true →
      s.blocked.segv = true → Step c s { s with dead := true }
  | foreignEnter (s : S P) : s.dead = false → s.hung = false → appCode s.stack = true →
      s.blocked.segv = false →
      Step c s { s with stack := .chain s.blocked :: s.stack, blocked := smashMask c s.blocked }
  | lockHung (s : S P) (sv : Mask) (p : P) (r : List (Frame P)) : s.dead = false →
      s.hung = false → s.stack = .smash sv p .lock :: r → s.lock p = true →
      Step c s { s with hung := true }
  | lockTake (s : S P) (sv : Mask) (p : P) (r : List (Frame P)) : s.dead = false →
      s.hung = false → s.stack = .smash sv p .lock :: r → s.lock p = false →
      Step c s { s with lock := upd s.lock p true, stack := .smash sv p .restore :: r }
  | finish (s : S P) (sv : Mask) (p : P) (r : List (Frame P)) : s.dead = false →
      s.hung = false → s.stack = .smash sv p .restore :: r →
      Step c s { s with prot := upd s.prot p .rw, lock := upd s.lock p false,
                        stack := r, blocked := sv }
  | chainCall (s : S P) (sv : Mask) (r : List (Frame P)) : s.dead = false → s.hung = false →
      s.stack = .chain sv :: r →
      Step c s { s with stack := .segvh s.blocked :: s.stack,
                        blocked := chainEntryMask c sv s.blocked }
  | segvReturn (s : S P) (a sv : Mask) (r : List (Frame P)) : s.dead = false →
      s.hung = false → s.stack = .segvh a :: .chain sv :: r →
      Step c s { s with stack := r, blocked := sv }
  | segvLongjmp (s : S P) (a sv : Mask) (r : List (Frame P)) : s.dead = false →
      s.hung = false → s.stack = .segvh a :: .chain sv :: r →
      Step c s { s with stack := r }
  | urgReturn (s : S P) (sv : Mask) (r : List (Frame P)) : s.dead = false → s.hung = false →
      s.stack = .urg sv :: r → Step c s { s with stack := r, blocked := sv }

inductive Reachable (c : Cfg) : S P → Prop where
  | init : Reachable c init
  | step {s t : S P} : Reachable c s → Step c s t → Reachable c t

/-- No async handler frame sits above a smash frame. -/
def NoAsyncInsideRestore : List (Frame P) → Prop
  | [] => True
  | f :: r => (∀ g ∈ r, g.isSmash = true → f.isUrg = false) ∧ NoAsyncInsideRestore r

def headSmash : List (Frame P) → Bool
  | [] => false
  | f :: _ => f.isSmash

/-- The inductive invariant of the fixed system. -/
structure Inv (s : S P) : Prop where
  dead : s.dead = false
  hung : s.hung = false
  segv : s.blocked.segv = false
  savedSegv : ∀ f ∈ s.stack, f.saved.segv = false
  smashTop : ∀ f ∈ s.stack.tail, f.isSmash = false
  smashUrg : headSmash s.stack = true → s.blocked.urg = true
  lockTop : ∀ p, s.lock p = true → ∃ sv r, s.stack = .smash sv p .restore :: r

def Fixed (c : Cfg) : Prop := c.sigactionFix = true ∧ c.faultMaskFix = true ∧ c.chainMask = true

theorem inv_init : Inv (init : S P) where
  dead := rfl
  hung := rfl
  segv := rfl
  savedSegv := fun _ h => nomatch h
  smashTop := fun _ h => nomatch h
  smashUrg := fun h => nomatch h
  lockTop := fun _ h => nomatch h

theorem noSmash_of : ∀ (l : List (Frame P)), (∀ f ∈ l.tail, f.isSmash = false) →
    headSmash l = false → ∀ f ∈ l, f.isSmash = false
  | [], _, _, _, h => nomatch h
  | g :: _, ht, hh, f, hf => by
      cases hf with
      | head => exact hh
      | tail _ hm => exact ht f hm

theorem head_of_app : ∀ l : List (Frame P), appCode l = true → headSmash l = false
  | [], _ => rfl
  | .urg _ :: _, _ => rfl
  | .segvh _ :: _, _ => rfl
  | .chain _ :: _, h => by simp [appCode] at h
  | .smash _ _ _ :: _, h => by simp [appCode] at h

/-- a pushed frame: the new tail is the old stack, which has no smash frame -/
theorem push_top {l : List (Frame P)} (f : Frame P) (ht : ∀ g ∈ l.tail, g.isSmash = false)
    (hh : headSmash l = false) : ∀ g ∈ (f :: l).tail, g.isSmash = false :=
  noSmash_of l ht hh

/-- a popped stack's tail and head are smash-free -/
theorem pop_top {l r : List (Frame P)} (ht : ∀ g ∈ l.tail, g.isSmash = false) (a : Frame P)
    (k : List (Frame P)) (hk : l = a :: (k ++ r)) :
    (∀ g ∈ r.tail, g.isSmash = false) ∧ headSmash r = false := by
  have hsub : ∀ g ∈ r, g.isSmash = false := by
    intro g hg
    apply ht g
    rw [hk]
    exact List.mem_append_right k hg
  constructor
  · intro g hg
    cases r with
    | nil => exact nomatch hg
    | cons b r' => exact hsub g (List.Mem.tail _ hg)
  · cases r with
    | nil => rfl
    | cons b r' => exact hsub b (List.Mem.head _)

theorem inv_step {c : Cfg} (hc : Fixed c) {s t : S P} (hi : Inv s) (hs : Step c s t) : Inv t := by
  obtain ⟨h1, h2, h3⟩ := hc
  obtain ⟨hd, hh, hseg, hsv, htop, hurg, hlock⟩ := hi
  cases hs with
  | compress p _ _ => exact ⟨hd, hh, hseg, hsv, htop, hurg, hlock⟩
  | send => exact ⟨hd, hh, hseg, hsv, htop, hurg, hlock⟩
  | sigmask u _ _ hst =>
      refine ⟨hd, hh, hseg, hsv, htop, ?_, hlock⟩
      intro hm; rw [hst] at hm; simp [headSmash] at hm
  | deliver _ _ _ hu =>
      have hhd : headSmash s.stack = false := by
        cases e : headSmash s.stack
        · rfl
        · have := hurg e; rw [this] at hu; exact nomatch hu
      refine ⟨hd, hh, ?_, ?_, push_top _ htop hhd, fun h => by simp [headSmash, Frame.isSmash] at h, ?_⟩
      · simp [deliverMask, hseg, h1]
      · intro f hf
        cases hf with
        | head => exact hseg
        | tail _ hf => exact hsv f hf
      · intro p hp
        obtain ⟨sv, r, hst⟩ := hlock p hp
        rw [hst] at hhd; simp [headSmash, Frame.isSmash] at hhd
  | faultDie p _ _ _ _ hb => rw [hseg] at hb; exact nomatch hb
  | faultEnter p _ _ hac _ _ =>
      have hhd := head_of_app _ hac
      refine ⟨hd, hh, hseg, ?_, push_top _ htop hhd, ?_, ?_⟩
      · intro f hf
        cases hf with
        | head => exact hseg
        | tail _ hf => exact hsv f hf
      · intro _; show (s.blocked.urg || c.faultMaskFix) = true; rw [h2]; simp
      · intro q hq
        obtain ⟨sv, r, hst⟩ := hlock q hq
        rw [hst] at hhd; simp [headSmash, Frame.isSmash] at hhd
  | foreignDie _ _ _ hb => rw [hseg] at hb; exact nomatch hb
  | foreignEnter _ _ hac _ =>
      have hhd := head_of_app _ hac
      refine ⟨hd, hh, hseg, ?_, push_top _ htop hhd, fun h => by simp [headSmash, Frame.isSmash] at h, ?_⟩
      · intro f hf
        cases hf with
        | head => exact hseg
        | tail _ hf => exact hsv f hf
      · intro q hq
        obtain ⟨sv, r, hst⟩ := hlock q hq
        rw [hst] at hhd; simp [headSmash, Frame.isSmash] at hhd
  | lockHung sv p r _ _ hst hl =>
      obtain ⟨sv', r', hst'⟩ := hlock p hl
      rw [hst] at hst'; cases hst'
  | lockTake sv p r _ _ hst hl =>
      refine ⟨hd, hh, hseg, ?_, ?_, ?_, ?_⟩
      · intro f hf
        cases hf with
        | head => exact hsv (.smash sv p .lock) (by rw [hst]; exact List.Mem.head _)
        | tail _ hf => exact hsv f (by rw [hst]; exact List.Mem.tail _ hf)
      · intro f hf; exact htop f (by rw [hst]; exact hf)
      · intro _; exact hurg (by rw [hst]; rfl)
      · intro q hq
        show ∃ sv' r', Frame.smash sv p SPc.restore :: r = Frame.smash sv' q SPc.restore :: r'
        by_cases hqp : q = p
        · subst hqp; exact ⟨sv, r, rfl⟩
        · have e : upd s.lock p true q = s.lock q := by simp [upd, hqp]
          have : s.lock q = true := by rw [← e]; exact hq
          obtain ⟨sv', r', hst'⟩ := hlock q this
          rw [hst] at hst'; cases hst'
  | finish sv p r _ _ hst =>
      have hp := pop_top htop (.smash sv p .restore) [] (by rw [hst]; rfl)
      refine ⟨hd, hh, ?_, ?_, hp.1, ?_, ?_⟩
      · exact hsv _ (by rw [hst]; exact List.Mem.head _)
      · intro f hf; exact hsv f (by rw [hst]; exact List.Mem.tail _ hf)
      · intro h; rw [hp.2] at h; exact nomatch h
      · intro q hq
        by_cases hqp : q = p
        · subst hqp; simp [upd] at hq
        · have e : upd s.lock p false q = s.lock q := by simp [upd, hqp]
          have : s.lock q = true := by rw [← e]; exact hq
          obtain ⟨sv', r', hst'⟩ := hlock q this
          rw [hst] at hst'; cases hst'; exact absurd rfl hqp
  | chainCall sv r _ _ hst =>
      have hhd : headSmash s.stack = false := by rw [hst]; rfl
      refine ⟨hd, hh, ?_, ?_, push_top _ htop hhd, fun h => by simp [headSmash, Frame.isSmash] at h, ?_⟩
      · simp [chainEntryMask, h3, h2, kernelMask]
      · intro f hf
        cases hf with
        | head => exact hseg
        | tail _ hf => exact hsv f hf
      · intro q hq
        obtain ⟨sv', r', hst'⟩ := hlock q hq
        rw [hst] at hst'; cases hst'
  | segvReturn a sv r _ _ hst =>
      have hp := pop_top htop (.segvh a) [.chain sv] (by rw [hst]; rfl)
      refine ⟨hd, hh, ?_, ?_, hp.1, ?_, ?_⟩
      · exact hsv _ (by rw [hst]; exact List.Mem.tail _ (List.Mem.head _))
      · intro f hf; exact hsv f (by rw [hst]; exact List.Mem.tail _ (List.Mem.tail _ hf))
      · intro h; rw [hp.2] at h; exact nomatch h
      · intro q hq
        obtain ⟨sv', r', hst'⟩ := hlock q hq
        rw [hst] at hst'; cases hst'
  | segvLongjmp a sv r _ _ hst =>
      have hp := pop_top htop (.segvh a) [.chain sv] (by rw [hst]; rfl)
      refine ⟨hd, hh, hseg, ?_, hp.1, ?_, ?_⟩
      · intro f hf; exact hsv f (by rw [hst]; exact List.Mem.tail _ (List.Mem.tail _ hf))
      · intro h; rw [hp.2] at h; exact nomatch h
      · intro q hq
        obtain ⟨sv', r', hst'⟩ := hlock q hq
        rw [hst] at hst'; cases hst'
  | urgReturn sv r _ _ hst =>
      have hp := pop_top htop (.urg sv) [] (by rw [hst]; rfl)
      refine ⟨hd, hh, ?_, ?_, hp.1, ?_, ?_⟩
      · exact hsv _ (by rw [hst]; exact List.Mem.head _)
      · intro f hf; exact hsv f (by rw [hst]; exact List.Mem.tail _ hf)
      · intro h; rw [hp.2] at h; exact nomatch h
      · intro q hq
        obtain ⟨sv', r', hst'⟩ := hlock q hq
        rw [hst] at hst'; cases hst'

theorem reachable_inv {c : Cfg} (hc : Fixed c) {s : S P} (h : Reachable c s) : Inv s := by
  induction h with
  | init => exact inv_init
  | step _ hs ih => exact inv_step hc ih hs

/-- A stack whose tail has no smash frame has no async frame above one. -/
theorem noAsync_of_top : ∀ (l : List (Frame P)), (∀ f ∈ l.tail, f.isSmash = false) →
    NoAsyncInsideRestore l
  | [], _ => trivial
  | f :: r, h => by
      refine ⟨fun g hg hsm => ?_, noAsync_of_top r (fun g hg => ?_)⟩
      · rw [h g hg] at hsm; exact nomatch hsm
      · cases r with
        | nil => exact nomatch hg
        | cons _ _ => exact h g (List.Mem.tail _ hg)

/-- The fix, for any app (any sa_mask, SA_NODEFER or not, any SIGSEGV
    handler mask), any number of pages and signals: never killed by a fault
    with segv blocked, never spinning on its own page lock, and no async
    handler ever runs above smash's handler. -/
theorem fixed_safe {c : Cfg} (hc : Fixed c) {s : S P} (h : Reachable c s) :
    s.dead = false ∧ s.hung = false ∧ NoAsyncInsideRestore s.stack := by
  have hi := reachable_inv hc h
  exact ⟨hi.dead, hi.hung, noAsync_of_top _ hi.smashTop⟩

/-- With the fix, a chained SIGSEGV handler starts with the kernel's mask
    (the interrupted mask and its sa_mask) minus segv. -/
theorem chain_entry_kernel {c : Cfg} (hc : Fixed c) (sv b : Mask) :
    chainEntryMask c sv b = kernelMask c sv := by
  obtain ⟨_, h2, h3⟩ := hc
  simp [chainEntryMask, h2, h3]

/-! Witnesses (one page: `Unit`). Go's handler: full sa_mask, no SA_NODEFER. -/

def go (sa fm cm : Bool) : Cfg := ⟨sa, fm, cm, true, true, false, false⟩

def s0 : S Unit := init
def s1 : S Unit := { s0 with prot := upd s0.prot () .none }

/-- No sigaction wrapper: Go's SIGURG handler touches a compressed page. -/
theorem samask_dies : ∃ s : S Unit, Reachable (go false true true) s ∧ s.dead = true := by
  let s2 : S Unit := { s1 with pending := true }
  let s3 : S Unit := { s2 with pending := false, stack := .urg s2.blocked :: s2.stack,
                               blocked := deliverMask (go false true true) s2.blocked }
  have r1 : Reachable (go false true true) s1 := .step .init (Step.compress s0 () rfl rfl)
  have r2 : Reachable (go false true true) s2 := .step r1 (Step.send s1)
  have r3 : Reachable (go false true true) s3 := .step r2 (Step.deliver s2 rfl rfl rfl rfl)
  exact ⟨_, .step r3 (Step.faultDie s3 () rfl rfl rfl rfl rfl), rfl⟩

/-- master (neither fix): the fault enters smash, SIGURG runs inside the
    restore, and Go's handler faults with segv blocked (go-ycsb classic). -/
theorem master_nested_dies :
    ∃ s : S Unit, Reachable (go false false false) s ∧ s.dead = true ∧
      ∃ sv f r, s.stack = .urg sv :: .smash f () .restore :: r := by
  let c := go false false false
  let s2 : S Unit := { s1 with stack := .smash s1.blocked () .lock :: s1.stack,
                               blocked := smashMask c s1.blocked }
  let s3 : S Unit := { s2 with lock := upd s2.lock () true,
                               stack := [.smash ⟨false, false⟩ () .restore] }
  let s4 : S Unit := { s3 with pending := true }
  let s5 : S Unit := { s4 with pending := false, stack := .urg s4.blocked :: s4.stack,
                               blocked := deliverMask c s4.blocked }
  have r1 : Reachable c s1 := .step .init (Step.compress s0 () rfl rfl)
  have r2 : Reachable c s2 := .step r1 (Step.faultEnter s1 () rfl rfl rfl rfl rfl)
  have r3 : Reachable c s3 := .step r2 (Step.lockTake s2 ⟨false, false⟩ () [] rfl rfl rfl rfl)
  have r4 : Reachable c s4 := .step r3 (Step.send s3)
  have r5 : Reachable c s5 := .step r4 (Step.deliver s4 rfl rfl rfl rfl)
  exact ⟨_, .step r5 (Step.faultDie s5 () rfl rfl rfl rfl rfl), rfl, _, _, _, rfl⟩

/-- Wrapper only (SMASH_FAULT_MASK=0): the async handler runs inside the
    restore, touches the half-restored page, and smash spins on its own lock. -/
theorem nested_hangs : ∃ s : S Unit, Reachable (go true false false) s ∧ s.hung = true := by
  let c := go true false false
  let s2 : S Unit := { s1 with stack := .smash s1.blocked () .lock :: s1.stack,
                               blocked := smashMask c s1.blocked }
  let s3 : S Unit := { s2 with lock := upd s2.lock () true,
                               stack := [.smash ⟨false, false⟩ () .restore] }
  let s4 : S Unit := { s3 with pending := true }
  let s5 : S Unit := { s4 with pending := false, stack := .urg s4.blocked :: s4.stack,
                               blocked := deliverMask c s4.blocked }
  let s6 : S Unit := { s5 with stack := .smash s5.blocked () .lock :: s5.stack,
                               blocked := smashMask c s5.blocked }
  have r1 : Reachable c s1 := .step .init (Step.compress s0 () rfl rfl)
  have r2 : Reachable c s2 := .step r1 (Step.faultEnter s1 () rfl rfl rfl rfl rfl)
  have r3 : Reachable c s3 := .step r2 (Step.lockTake s2 ⟨false, false⟩ () [] rfl rfl rfl rfl)
  have r4 : Reachable c s4 := .step r3 (Step.send s3)
  have r5 : Reachable c s5 := .step r4 (Step.deliver s4 rfl rfl rfl rfl)
  have r6 : Reachable c s6 := .step r5 (Step.faultEnter s5 () rfl rfl rfl rfl rfl)
  exact ⟨_, .step r6 (Step.lockHung s6 _ () _ rfl rfl rfl rfl), rfl⟩

/-- The same configuration violates NoAsyncInsideRestore. -/
theorem nested_inside : ∃ s : S Unit, Reachable (go true false false) s ∧
    ¬ NoAsyncInsideRestore s.stack := by
  let c := go true false false
  let s2 : S Unit := { s1 with stack := .smash s1.blocked () .lock :: s1.stack,
                               blocked := smashMask c s1.blocked }
  let s3 : S Unit := { s2 with pending := true }
  let s4 : S Unit := { s3 with pending := false, stack := .urg s3.blocked :: s3.stack,
                               blocked := deliverMask c s3.blocked }
  have r1 : Reachable c s1 := .step .init (Step.compress s0 () rfl rfl)
  have r2 : Reachable c s2 := .step r1 (Step.faultEnter s1 () rfl rfl rfl rfl rfl)
  have r3 : Reachable c s3 := .step r2 (Step.send s2)
  have r4 : Reachable c s4 := .step r3 (Step.deliver s3 rfl rfl rfl rfl)
  refine ⟨s4, r4, fun h => ?_⟩
  exact absurd (h.1 (.smash ⟨false, false⟩ () .lock) (List.Mem.head _) rfl) (by decide)

/-- No enterChainedMask: the chained handler runs with smash's full mask, not
    the kernel's (here: urg blocked instead of nothing). -/
theorem nochain_mask : ∃ s : S Unit, Reachable (go true true false) s ∧
    ∃ a sv r, s.stack = .segvh a :: .chain sv :: r ∧
      s.blocked ≠ kernelMask (go true true false) sv := by
  let c := go true true false
  let s2 : S Unit := { s0 with stack := .chain s0.blocked :: s0.stack,
                               blocked := smashMask c s0.blocked }
  let s3 : S Unit := { s2 with stack := .segvh s2.blocked :: s2.stack,
                               blocked := chainEntryMask c ⟨false, false⟩ s2.blocked }
  have r2 : Reachable c s2 := .step .init (Step.foreignEnter s0 rfl rfl rfl rfl)
  have r3 : Reachable c s3 := .step r2 (Step.chainCall s2 ⟨false, false⟩ [] rfl rfl rfl)
  exact ⟨s3, r3, _, _, _, rfl, by decide⟩

end SmashHandlerMask

#print axioms SmashHandlerMask.fixed_safe
#print axioms SmashHandlerMask.chain_entry_kernel
#print axioms SmashHandlerMask.samask_dies
#print axioms SmashHandlerMask.master_nested_dies
#print axioms SmashHandlerMask.nested_hangs
#print axioms SmashHandlerMask.nested_inside
#print axioms SmashHandlerMask.nochain_mask

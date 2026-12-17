/-
  SmashTrimHandoff: CompressStore::trim() with the shard lock dropped
  between chunks (src/compress/compress_store.h: trimShardChunked,
  trimBinChunked, trimHandOff). Companion to model/SmashTrimHandoff.tla.

  Part 1, the free lists and the candidate pages, for ANY slot type S, page
  type P, header map `hdr`, coverage relation `cover`, and any number of bins.
  Each bin is two lists: `pre` (nodes the walk has looked at and kept, plus
  nodes pushed since) and `todo` (not looked at yet). Every step is one hold
  of the shard lock, and steps interleave arbitrarily, so this covers the
  trimmer dropping the lock between any two steps:
    alloc s       a store makes s live (accountSlot -> clearDead clears the
                  candidate bit of every page s covers)
    free s        a release makes s not live
    unlink b s    a store takes node s off bin b (tryFreeList)
    push b s      pushFree: s goes on bin b (clears the candidate bit of
                  s's header page)
    snap          the pass starts: the candidates are some pages with no live
                  slot on them (dead_bits), every bin is to be walked
    keep / drop   the walk looks at the next node of a bin: on a candidate
                  page it is unlinked, otherwise kept
    restart b     the walk starts bin b over (bin_gen changed)
    abandon       too many restarts: no candidates this pass
    endWalk       every bin walked
    decommit p    a candidate page is decommitted (madvise)
    endPass
  The walk order of the code (bin by bin, from the cursor) is one of the
  orders allowed here. `Var` turns off either candidate clear (the two
  data-corrupting variants).

  Part 2, the cursor: a walk resumed from the node it kept last is sound when
  the bin's generation is unchanged, because the generation counts unlinks
  and a push never removes a node.

  Part 3, the handoff: with the trimmer acquiring only when every waiting
  store/release has been served (tickets), a waiter waits for at most the
  hold in progress when it arrived, even while it is off a CPU. The old
  spin-only handoff does not have that bound (spinonly_waits_two). The
  code's time cap on the wait (kTrimHandoffMaxNs) is not modeled.

  Theorems: `reachable_safe` (no live slot on a decommitted page, no free-list
  node header on one), `nocleardead_lost`, `nopushclear_lost`,
  `resume_sound`, `nogen_stale`, `handoff_wait_bound`, `nohandoff_waits_two`,
  `spinonly_waits_two`.
-/

namespace SmashTrimHandoff

/-! ## Part 1: candidates, free lists, decommit -/

inductive Phase | idle | walk | decommit
  deriving DecidableEq

structure Geo (S P : Type) where
  hdr   : S → P
  cover : S → P → Prop

structure Var where
  clearOnLive : Bool   -- clearDead clears the candidate bit
  clearOnPush : Bool   -- pushFree clears the candidate bit

def fixedVar : Var := ⟨true, true⟩

structure St (S P : Type) where
  live  : S → Prop
  pre   : Nat → List S
  todo  : Nat → List S
  gone  : P → Prop
  cand  : P → Prop
  phase : Phase

variable {S P : Type} [DecidableEq S]

def upd {α : Type} (f : Nat → α) (b : Nat) (v : α) : Nat → α :=
  fun b' => if b' = b then v else f b'

inductive Step (g : Geo S P) (v : Var) : St S P → St S P → Prop
  | alloc (st : St S P) (s : S) :
      Step g v st { st with
        live := fun x => x = s ∨ st.live x,
        gone := fun p => st.gone p ∧ ¬ g.cover s p,
        cand := fun p => st.cand p ∧ (v.clearOnLive = true → ¬ g.cover s p) }
  | free (st : St S P) (s : S) :
      Step g v st { st with live := fun x => x ≠ s ∧ st.live x }
  | unlink (st : St S P) (b : Nat) (s : S) :
      Step g v st { st with
        pre := upd st.pre b ((st.pre b).erase s),
        todo := upd st.todo b ((st.todo b).erase s) }
  | push (st : St S P) (b : Nat) (s : S) :
      Step g v st { st with
        pre := upd st.pre b (s :: st.pre b),
        gone := fun p => st.gone p ∧ p ≠ g.hdr s,
        cand := fun p => st.cand p ∧ (v.clearOnPush = true → p ≠ g.hdr s) }
  | snap (st : St S P) (c : P → Prop)
      (hidle : st.phase = .idle)
      (hdead : ∀ p, c p → ¬ st.gone p ∧ ∀ s, st.live s → ¬ g.cover s p) :
      Step g v st { st with
        cand := c, phase := .walk,
        pre := fun _ => [], todo := fun b => st.pre b ++ st.todo b }
  | keep (st : St S P) (b : Nat) (x : S) (t : List S)
      (hw : st.phase = .walk) (hx : st.todo b = x :: t) (hc : ¬ st.cand (g.hdr x)) :
      Step g v st { st with
        todo := upd st.todo b t, pre := upd st.pre b (x :: st.pre b) }
  | drop (st : St S P) (b : Nat) (x : S) (t : List S)
      (hw : st.phase = .walk) (hx : st.todo b = x :: t) (hc : st.cand (g.hdr x)) :
      Step g v st { st with todo := upd st.todo b t }
  | restart (st : St S P) (b : Nat) (hw : st.phase = .walk) :
      Step g v st { st with
        pre := upd st.pre b [], todo := upd st.todo b (st.pre b ++ st.todo b) }
  | abandon (st : St S P) (hw : st.phase = .walk) :
      Step g v st { st with
        cand := fun _ => False, phase := .decommit,
        pre := fun b => st.pre b ++ st.todo b, todo := fun _ => [] }
  | endWalk (st : St S P) (hw : st.phase = .walk) (hdone : ∀ b, st.todo b = []) :
      Step g v st { st with phase := .decommit }
  | decommit (st : St S P) (p : P) (hd : st.phase = .decommit) (hc : st.cand p) :
      Step g v st { st with
        gone := fun q => q = p ∨ st.gone q,
        cand := fun q => q ≠ p ∧ st.cand q }
  | endPass (st : St S P) (hd : st.phase = .decommit) :
      Step g v st { st with phase := .idle, cand := fun _ => False }

def Init (st : St S P) : Prop :=
  (∀ p, ¬ st.gone p) ∧ (∀ p, ¬ st.cand p) ∧ st.phase = .idle

inductive Reachable (g : Geo S P) (v : Var) : St S P → Prop
  | init (st : St S P) : Init st → Reachable g v st
  | step (a b : St S P) : Reachable g v a → Step g v a b → Reachable g v b

/-- The safety property. -/
def Safe (g : Geo S P) (st : St S P) : Prop :=
  (∀ s p, st.live s → g.cover s p → ¬ st.gone p) ∧
  (∀ b s, s ∈ st.pre b ++ st.todo b → ¬ st.gone (g.hdr s))

/-- The inductive invariant. -/
def Inv (g : Geo S P) (st : St S P) : Prop :=
  (∀ s p, st.live s → g.cover s p → ¬ st.cand p ∧ ¬ st.gone p) ∧
  (∀ b s, s ∈ st.pre b → ¬ st.cand (g.hdr s) ∧ ¬ st.gone (g.hdr s)) ∧
  (∀ b s, s ∈ st.todo b → ¬ st.gone (g.hdr s)) ∧
  (st.phase = .decommit → ∀ b, st.todo b = [])

theorem inv_safe (g : Geo S P) (st : St S P) (h : Inv g st) : Safe g st := by
  obtain ⟨h1, h2, h3, _⟩ := h
  refine ⟨fun s p hl hc => (h1 s p hl hc).2, fun b s hm => ?_⟩
  rcases List.mem_append.mp hm with hm | hm
  · exact (h2 b s hm).2
  · exact h3 b s hm

theorem inv_init (g : Geo S P) (st : St S P) (h : Init st) : Inv g st := by
  obtain ⟨hg, hc, hp⟩ := h
  refine ⟨fun s p _ _ => ⟨hc p, hg p⟩, fun b s _ => ⟨hc _, hg _⟩, fun b s _ => hg _, ?_⟩
  intro hd; rw [hp] at hd; cases hd

theorem mem_upd {α : Type} (f : Nat → List α) (b b' : Nat) (l : List α) (x : α)
    (h : x ∈ upd f b l b') : (b' = b ∧ x ∈ l) ∨ (b' ≠ b ∧ x ∈ f b') := by
  unfold upd at h
  by_cases hb : b' = b
  · rw [if_pos hb] at h; exact Or.inl ⟨hb, h⟩
  · rw [if_neg hb] at h; exact Or.inr ⟨hb, h⟩

theorem inv_step (g : Geo S P) (st st' : St S P) (h : Inv g st) (hs : Step g fixedVar st st') :
    Inv g st' := by
  obtain ⟨h1, h2, h3, h4⟩ := h
  cases hs with
  | alloc s =>
    refine ⟨?_, ?_, ?_, h4⟩
    · intro x p hl hc
      rcases hl with hx | hl
      · subst hx; exact ⟨fun ⟨_, hn⟩ => hn rfl hc, fun ⟨_, hn⟩ => hn hc⟩
      · exact ⟨fun ⟨hcp, _⟩ => (h1 x p hl hc).1 hcp, fun ⟨hgp, _⟩ => (h1 x p hl hc).2 hgp⟩
    · intro b x hm
      exact ⟨fun ⟨hcp, _⟩ => (h2 b x hm).1 hcp, fun ⟨hgp, _⟩ => (h2 b x hm).2 hgp⟩
    · intro b x hm ⟨hgp, _⟩; exact h3 b x hm hgp
  | free s =>
    exact ⟨fun x p hl hc => h1 x p hl.2 hc, h2, h3, h4⟩
  | unlink b s =>
    refine ⟨h1, ?_, ?_, ?_⟩
    · intro b' x hm
      rcases mem_upd _ _ _ _ _ hm with ⟨hb, hm⟩ | ⟨_, hm⟩
      · subst hb; exact h2 _ x (List.mem_of_mem_erase hm)
      · exact h2 b' x hm
    · intro b' x hm
      rcases mem_upd _ _ _ _ _ hm with ⟨hb, hm⟩ | ⟨_, hm⟩
      · subst hb; exact h3 _ x (List.mem_of_mem_erase hm)
      · exact h3 b' x hm
    · intro hd b'
      have := h4 hd b'
      show upd st.todo b ((st.todo b).erase s) b' = []
      unfold upd; by_cases hb : b' = b
      · subst hb; simp [this]
      · simp [hb, this]
  | push b s =>
    refine ⟨?_, ?_, ?_, h4⟩
    · intro x p hl hc
      exact ⟨fun ⟨hcp, _⟩ => (h1 x p hl hc).1 hcp, fun ⟨hgp, _⟩ => (h1 x p hl hc).2 hgp⟩
    · intro b' x hm
      rcases mem_upd _ _ _ _ _ hm with ⟨hb, hm⟩ | ⟨_, hm⟩
      · rcases List.mem_cons.mp hm with hx | hm
        · subst hx; exact ⟨fun ⟨_, hn⟩ => hn rfl rfl, fun ⟨_, hn⟩ => hn rfl⟩
        · subst hb
          exact ⟨fun ⟨hcp, _⟩ => (h2 _ x hm).1 hcp, fun ⟨hgp, _⟩ => (h2 _ x hm).2 hgp⟩
      · exact ⟨fun ⟨hcp, _⟩ => (h2 b' x hm).1 hcp, fun ⟨hgp, _⟩ => (h2 b' x hm).2 hgp⟩
    · intro b' x hm ⟨hgp, _⟩; exact h3 b' x hm hgp
  | snap c _ hdead =>
    refine ⟨?_, ?_, ?_, ?_⟩
    · intro x p hl hc
      exact ⟨fun hcp => (hdead p hcp).2 x hl hc, (h1 x p hl hc).2⟩
    · intro b x hm; cases hm
    · intro b x hm
      rcases List.mem_append.mp hm with hm | hm
      · exact (h2 b x hm).2
      · exact h3 b x hm
    · intro hd; cases hd
  | keep b x t hw hx hc =>
    refine ⟨h1, ?_, ?_, ?_⟩
    · intro b' y hm
      rcases mem_upd _ _ _ _ _ hm with ⟨hb, hm⟩ | ⟨_, hm⟩
      · rcases List.mem_cons.mp hm with hy | hm
        · subst hy; subst hb
          exact ⟨hc, h3 _ _ (by rw [hx]; exact List.mem_cons_self ..)⟩
        · subst hb; exact h2 _ y hm
      · exact h2 b' y hm
    · intro b' y hm
      rcases mem_upd st.todo b b' t y hm with ⟨hb, hm'⟩ | ⟨_, hm⟩
      · subst hb; exact h3 _ y (by rw [hx]; exact List.mem_cons_of_mem _ hm')
      · exact h3 b' y hm
    · intro hd; rw [hw] at hd; cases hd
  | drop b x t hw hx _ =>
    refine ⟨h1, h2, ?_, ?_⟩
    · intro b' y hm
      rcases mem_upd st.todo b b' t y hm with ⟨hb, hm'⟩ | ⟨_, hm⟩
      · subst hb; exact h3 _ y (by rw [hx]; exact List.mem_cons_of_mem _ hm')
      · exact h3 b' y hm
    · intro hd; rw [hw] at hd; cases hd
  | restart b hw =>
    refine ⟨h1, ?_, ?_, ?_⟩
    · intro b' y hm
      rcases mem_upd _ _ _ _ _ hm with ⟨_, hm⟩ | ⟨_, hm⟩
      · cases hm
      · exact h2 b' y hm
    · intro b' y hm
      rcases mem_upd _ _ _ _ _ hm with ⟨hb, hm⟩ | ⟨_, hm⟩
      · subst hb
        rcases List.mem_append.mp hm with hm | hm
        · exact (h2 _ y hm).2
        · exact h3 _ y hm
      · exact h3 b' y hm
    · intro hd; rw [hw] at hd; cases hd
  | abandon _ =>
    refine ⟨fun x p hl hc => ⟨id, (h1 x p hl hc).2⟩, ?_, (fun _ _ hm => by cases hm),
      fun _ _ => rfl⟩
    intro b y hm
    refine ⟨id, ?_⟩
    rcases List.mem_append.mp hm with hm | hm
    · exact (h2 b y hm).2
    · exact h3 b y hm
  | endWalk _ hdone =>
    exact ⟨h1, h2, h3, fun _ => hdone⟩
  | decommit p hd hc =>
    refine ⟨?_, ?_, ?_, h4⟩
    · intro x q hl hcov
      refine ⟨fun ⟨_, hcq⟩ => (h1 x q hl hcov).1 hcq, ?_⟩
      rintro (hq | hgq)
      · subst hq; exact (h1 x _ hl hcov).1 hc
      · exact (h1 x q hl hcov).2 hgq
    · intro b y hm
      refine ⟨fun ⟨_, hcq⟩ => (h2 b y hm).1 hcq, ?_⟩
      rintro (hq | hgq)
      · exact (h2 b y hm).1 (by rw [hq]; exact hc)
      · exact (h2 b y hm).2 hgq
    · intro b y hm
      rw [h4 hd b] at hm; cases hm
  | endPass _ =>
    exact ⟨fun x p hl hc => ⟨id, (h1 x p hl hc).2⟩, fun b y hm => ⟨id, (h2 b y hm).2⟩,
      h3, fun hd => by cases hd⟩

theorem reachable_inv (g : Geo S P) (st : St S P) (h : Reachable g fixedVar st) : Inv g st := by
  induction h with
  | init st hi => exact inv_init g st hi
  | step a b _ hs ih => exact inv_step g a b ih hs

/-- The code (both clears on): every reachable state is safe. -/
theorem reachable_safe (g : Geo S P) (st : St S P) (h : Reachable g fixedVar st) : Safe g st :=
  inv_safe g st (reachable_inv g st h)

/-! ### The two broken variants: concrete traces (one slot, one page) -/

def g1 : Geo Unit Unit := ⟨fun _ => (), fun _ _ => True⟩

def s0 : St Unit Unit :=
  ⟨fun _ => False, fun _ => [], fun _ => [], fun _ => False, fun _ => False, .idle⟩

theorem s0_init : Init s0 := ⟨fun _ h => h, fun _ h => h, rfl⟩

/-- Without the clear in clearDead: the page is a candidate (dead), a store
    takes a slot on it after the snapshot, the pass decommits it. -/
theorem nocleardead_lost : ∃ st : St Unit Unit,
    Reachable g1 ⟨false, true⟩ st ∧ ¬ Safe g1 st := by
  let v : Var := ⟨false, true⟩
  let a1 : St Unit Unit := { s0 with cand := fun _ => True, phase := .walk,
                                     pre := fun _ => [], todo := fun b => s0.pre b ++ s0.todo b }
  have r1 : Reachable g1 v a1 :=
    .step _ _ (.init _ s0_init) (.snap s0 (fun _ => True) rfl (fun _ _ => ⟨id, fun _ h => h.elim⟩))
  let a2 : St Unit Unit := { a1 with
      live := fun x => x = () ∨ a1.live x,
      gone := fun p => a1.gone p ∧ ¬ g1.cover () p,
      cand := fun p => a1.cand p ∧ (v.clearOnLive = true → ¬ g1.cover () p) }
  have r2 : Reachable g1 v a2 := .step _ _ r1 (.alloc a1 ())
  let a3 : St Unit Unit := { a2 with phase := .decommit }
  have r3 : Reachable g1 v a3 := .step _ _ r2 (.endWalk a2 rfl (fun _ => rfl))
  have hc : a3.cand () := ⟨trivial, fun h _ => Bool.false_ne_true h⟩
  let a4 : St Unit Unit := { a3 with
      gone := fun q => q = () ∨ a3.gone q, cand := fun q => q ≠ () ∧ a3.cand q }
  have r4 : Reachable g1 v a4 := .step _ _ r3 (.decommit a3 () rfl hc)
  refine ⟨a4, r4, fun hsafe => hsafe.1 () () (Or.inl rfl) trivial (Or.inl rfl)⟩

/-- Without the clear in pushFree: a node is pushed (a split remainder) with
    its header on a candidate page after the walk passed its bin, and the
    pass decommits the page under the header. -/
theorem nopushclear_lost : ∃ st : St Unit Unit,
    Reachable g1 ⟨true, false⟩ st ∧ ¬ Safe g1 st := by
  let v : Var := ⟨true, false⟩
  let a1 : St Unit Unit := { s0 with cand := fun _ => True, phase := .walk,
                                     pre := fun _ => [], todo := fun b => s0.pre b ++ s0.todo b }
  have r1 : Reachable g1 v a1 :=
    .step _ _ (.init _ s0_init) (.snap s0 (fun _ => True) rfl (fun _ _ => ⟨id, fun _ h => h.elim⟩))
  let a2 : St Unit Unit := { a1 with phase := .decommit }
  have r2 : Reachable g1 v a2 := .step _ _ r1 (.endWalk a1 rfl (fun _ => rfl))
  let a3 : St Unit Unit := { a2 with
      pre := upd a2.pre 0 (() :: a2.pre 0),
      gone := fun p => a2.gone p ∧ p ≠ g1.hdr (),
      cand := fun p => a2.cand p ∧ (v.clearOnPush = true → p ≠ g1.hdr ()) }
  have r3 : Reachable g1 v a3 := .step _ _ r2 (.push a2 0 ())
  have hc : a3.cand () := ⟨trivial, fun h _ => Bool.false_ne_true h⟩
  let a4 : St Unit Unit := { a3 with
      gone := fun q => q = () ∨ a3.gone q, cand := fun q => q ≠ () ∧ a3.cand q }
  have r4 : Reachable g1 v a4 := .step _ _ r3 (.decommit a3 () rfl hc)
  refine ⟨a4, r4, fun hsafe => hsafe.2 0 () ?_ (Or.inl rfl)⟩
  show () ∈ upd a2.pre 0 (() :: a2.pre 0) 0 ++ a2.todo 0
  exact List.mem_append_left _ (by unfold upd; rw [if_pos rfl]; exact List.mem_cons_self ..)

/-! ## Part 2: resuming the walk from its cursor -/

/-- What other threads can do to a bin while the trimmer has the lock
    dropped: push a node at the head (pushFree) or unlink a node
    (tryFreeList, ++bin_gen). -/
inductive Op (S : Type) | push (x : S) | unlink (x : S)

def Op.apply : Op S → List S → List S
  | .push x, l => x :: l
  | .unlink x, l => l.erase x

def applyAll : List (Op S) → List S → List S
  | [], l => l
  | o :: os, l => applyAll os (o.apply l)

/-- bin_gen's increase over the ops. -/
def gen : List (Op S) → Nat
  | [] => 0
  | .push _ :: os => gen os
  | .unlink _ :: os => gen os + 1

/-- The generation check: if bin_gen is unchanged, the node the walk kept
    last is still on the bin, so following its next_offset is sound. -/
theorem resume_sound (ops : List (Op S)) (l : List S) (c : S)
    (hc : c ∈ l) (hg : gen ops = 0) : c ∈ applyAll ops l := by
  induction ops generalizing l with
  | nil => exact hc
  | cons o os ih =>
    cases o with
    | push x => exact ih (x :: l) (List.mem_cons_of_mem _ hc) hg
    | unlink x => simp [gen] at hg

/-- Without the check: a store takes the cursor node while the lock is
    dropped (its bytes are now a blob), and it is no longer on the bin. -/
theorem nogen_stale : ∃ (ops : List (Op Unit)) (l : List Unit) (c : Unit),
    c ∈ l ∧ c ∉ applyAll ops l :=
  ⟨[.unlink ()], [()], (), List.mem_cons_self .., by simp [applyAll, Op.apply]⟩

/-! ## Part 3: the handoff -/

/-- How the trimmer decides to re-take the lock between chunks:
    `none`   at once (no handoff);
    `spin`   when no waiter is left, or when the waiter is off a CPU (the
             first handoff waited only while it spun, and a waiter that is
             not running does not take the lock during the spin);
    `ticket` only when every ticket it saw is served (the code). -/
inductive Mode | none | spin | ticket
  deriving DecidableEq

/-- One store/release thread and the trimmer. `holds` counts trim holds
    that overlap the current wait. -/
structure H where
  lockTrim : Bool   -- the trimmer holds the lock
  waiting  : Bool   -- a store/release holds an unserved ticket
  onCpu    : Bool   -- that waiter is running
  holds    : Nat

def mayAcquire (m : Mode) (h : H) : Prop :=
  match m with
  | .none => True
  | .spin => h.waiting = false ∨ h.onCpu = false
  | .ticket => h.waiting = false

inductive HStep (m : Mode) : H → H → Prop
  | arriveBusy (h : H) (hl : h.lockTrim = true) (hw : h.waiting = false) :
      HStep m h ⟨true, true, true, 1⟩
  | offCpu (h : H) (hw : h.waiting = true) : HStep m h ⟨h.lockTrim, true, false, h.holds⟩
  | onCpu (h : H) (hw : h.waiting = true) : HStep m h ⟨h.lockTrim, true, true, h.holds⟩
  | served (h : H) (hl : h.lockTrim = false) (hw : h.waiting = true) (hc : h.onCpu = true) :
      HStep m h ⟨false, false, true, 0⟩
  | acquire (h : H) (hl : h.lockTrim = false) (hg : mayAcquire m h) :
      HStep m h ⟨true, h.waiting, h.onCpu, if h.waiting then h.holds + 1 else h.holds⟩
  | releaseLock (h : H) (hl : h.lockTrim = true) :
      HStep m h ⟨false, h.waiting, h.onCpu, h.holds⟩

inductive HReach (m : Mode) : H → Prop
  | init : HReach m ⟨false, false, true, 0⟩
  | step (a b : H) : HReach m a → HStep m a b → HReach m b

/-- The ticket handoff: a waiter waits for at most the hold in progress
    when it arrived, however long it is off a CPU. -/
theorem handoff_wait_bound (h : H) (r : HReach .ticket h) :
    h.holds ≤ 1 ∧ (h.waiting = false → h.holds = 0) := by
  induction r with
  | init => exact ⟨Nat.zero_le _, fun _ => rfl⟩
  | step a b _ hs ih =>
    cases hs with
    | arriveBusy => exact ⟨Nat.le_refl _, fun h => nomatch h⟩
    | offCpu => exact ⟨ih.1, fun h => nomatch h⟩
    | onCpu => exact ⟨ih.1, fun h => nomatch h⟩
    | served => exact ⟨Nat.zero_le _, fun _ => rfl⟩
    | acquire _ hg =>
      have hw : a.waiting = false := hg
      simp only [hw]
      exact ⟨ih.1, fun _ => ih.2 hw⟩
    | releaseLock => exact ih

/-- Without a handoff the trimmer takes the lock again while the release
    waits: the wait spans two holds (and in the code, any number). -/
theorem nohandoff_waits_two : HReach .none ⟨true, true, true, 2⟩ := by
  have r1 : HReach .none ⟨true, false, true, 0⟩ :=
    .step _ _ .init (.acquire ⟨false, false, true, 0⟩ rfl trivial)
  have r2 : HReach .none ⟨true, true, true, 1⟩ := .step _ _ r1 (.arriveBusy _ rfl rfl)
  have r3 : HReach .none ⟨false, true, true, 1⟩ := .step _ _ r2 (.releaseLock _ rfl)
  exact .step _ _ r3 (.acquire ⟨false, true, true, 1⟩ rfl trivial)

/-- The spin-only handoff: the waiter goes off its CPU while the trimmer
    holds the lock, the trimmer's spin runs out, it takes the lock again. -/
theorem spinonly_waits_two : HReach .spin ⟨true, true, false, 2⟩ := by
  have r1 : HReach .spin ⟨true, false, true, 0⟩ :=
    .step _ _ .init (.acquire ⟨false, false, true, 0⟩ rfl (Or.inl rfl))
  have r2 : HReach .spin ⟨true, true, true, 1⟩ := .step _ _ r1 (.arriveBusy _ rfl rfl)
  have r3 : HReach .spin ⟨true, true, false, 1⟩ := .step _ _ r2 (.offCpu _ rfl)
  have r4 : HReach .spin ⟨false, true, false, 1⟩ := .step _ _ r3 (.releaseLock _ rfl)
  exact .step _ _ r4 (.acquire ⟨false, true, false, 1⟩ rfl (Or.inr rfl))

end SmashTrimHandoff

#print axioms SmashTrimHandoff.reachable_safe
#print axioms SmashTrimHandoff.nocleardead_lost
#print axioms SmashTrimHandoff.nopushclear_lost
#print axioms SmashTrimHandoff.resume_sound
#print axioms SmashTrimHandoff.nogen_stale
#print axioms SmashTrimHandoff.handoff_wait_bound
#print axioms SmashTrimHandoff.nohandoff_waits_two
#print axioms SmashTrimHandoff.spinonly_waits_two

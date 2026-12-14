/-
  Lean 4 companion to model/SmashForkRestore.tla: fork() vs an in-flight
  decompress-on-fault restore (one page P, uffd mode).

  The race (master 84f0bb9): an app thread T faults on COMPRESSED P after
  uffdPrepareFork's scan passed it; restorePageContents puts the bytes in
  place and P becomes present + RW; T then blocks in releaseBlob on a
  CompressStore shard lock held by the atfork prepare, BEFORE
  compressed_[P] = {} / states_->set(ACTIVE). The child inherits P RW with
  correct bytes but state COMPRESSED and the old blob (or an emptied entry);
  it writes P without faulting, and a later child restore of P (prefetch /
  settlePinnedLocked / makeInert) installs the stale blob over that write, or
  decompresses the empty entry as the zero page.

  Abstraction (single page, Int values). Phase 2 + Phase B + the fork scan's
  forkPending()/page-lock exclusion are folded into `compress` (only before
  the fork prepare starts) and `scan` (waits for any in-flight restore,
  protects a COMPRESSED page). That exclusion -- no MISSING page reaches the
  child -- is the TLA+ model's NoMissingLiveInChild (checked, bounded); here
  it is assumed by construction and the proof is about the in-flight restore.
  uffd: a COMPRESSED page is MISSING (`present = false`) but its VMA may be RW.

  Variants: master (BUGGY), publishFirst (option 2: publish ACTIVE + clear the
  entry before releaseBlob -- still BUGGY), reconcile (fix option 1: the
  child's resetForFork marks a foreign-locked COMPRESSED page whose restore
  already landed ACTIVE and drops its blob), waitRestores (fix option 3:
  prepare waits for in-flight restores before taking the store locks, and no
  restore starts while they are held).

  Results:
    * `reconcile_safe`, `waitRestores_safe`: in every reachable state the
      child's accessible page holds the child's logical value, is present,
      and is never zero (ChildCoherent, NoMissingLiveInChild, ChildNoZero);
      a child COMPRESSED page is inaccessible and its blob is the child's
      data.
    * `master_violates_stale`, `master_violates_zero`,
      `publishFirst_violates`: concrete reachable child states that read a
      stale blob / a zero page over the child's data.
-/

set_option linter.unusedSectionVars false

namespace SmashForkRestore

inductive Variant where
  | master | publishFirst | reconcile | waitRestores | gate
  deriving DecidableEq, Repr

inductive PS where
  | active | compressed
  deriving DecidableEq, Repr

/-- T's program counter in handleFault's COMPRESSED case.
    locked: page lock taken; copied: bytes in place (UFFDIO_COPY / pwrite);
    rwd: mprotect RW done, about to releaseBlob (blocks on the shard lock);
    rel: releaseBlob done; cleared: compressed_[P] = {} done (ACTIVE next).
    publishFirst only: pub (RW, about to publish), releasing (published
    ACTIVE, unlocked, now in releaseBlob). -/
inductive TPC where
  | idle | locked | copied | rwd | rel | cleared | pub | releasing
  deriving DecidableEq, Repr

/-- Fork prepare progress: p0 (not paused), scanned (paused_ + uffdPrepareFork
    done), storeLocked (SmashHeap::lock incl. store shard locks), forked. -/
inductive PP where
  | p0 | scanned | storeLocked | forked
  deriving DecidableEq, Repr

structure S where
  st : PS
  prot : Bool          -- VMA RW
  present : Bool       -- frame present (uffd MISSING = false)
  bval : Nat           -- bytes in the frame (Nat: keeps simp off Int/Std order instances, propext only)
  data : Nat           -- parent's logical value
  blob : Option Nat    -- compressed_[P] (none = cleared entry)
  tpc : TPC
  prep : PP
  cst : PS
  cprot : Bool
  cpresent : Bool
  cbval : Nat
  cdata : Nat
  cblob : Option Nat

def init : S :=
  { st := .active, prot := true, present := true, bval := 1, data := 1, blob := none,
    tpc := .idle, prep := .p0, cst := .active, cprot := false, cpresent := false,
    cbval := 0, cdata := 0, cblob := none }

/-- T holds P's page lock (T0 .. T4 / TPub). -/
def TPC.lockHeld : TPC → Bool
  | .idle | .releasing => false
  | _ => true

def recon (v : Variant) (s : S) : Bool :=
  decide (v = .reconcile) && s.tpc.lockHeld && decide (s.st = .compressed) &&
    (decide (s.blob = none) || (s.prot && s.present))

/-- fork() + resetForFork: the child's copy of P. -/
def forkChild (v : Variant) (s : S) : S :=
  { s with prep := .forked,
           cst := if recon v s then .active else s.st,
           cblob := if recon v s then none else s.blob,
           cprot := s.prot, cpresent := s.present,
           cbval := if s.present then s.bval else 0,
           cdata := s.data }

def cRestore (s : S) (val : Nat) : S :=
  { s with cbval := val, cpresent := true, cprot := true, cst := .active, cblob := none }

inductive Step (v : Variant) : S → S → Prop
  -- parent
  | write (s : S) (h : s.prep ≠ .forked) (hp : s.present = true) (hr : s.prot = true) :
      Step v s { s with bval := s.data + 1, data := s.data + 1 }
  | compress (s : S) (h : s.prep = .p0) (ha : s.st = .active) (ht : s.tpc = .idle) :
      Step v s { s with st := .compressed, blob := some s.bval, present := false }
  | t0 (s : S) (h : s.prep ≠ .forked) (hc : s.st = .compressed)
      (hacc : s.prot = false ∨ s.present = false) (ht : s.tpc = .idle)
      (hw : (v = .waitRestores ∨ v = .gate) → s.prep ≠ .storeLocked)
      (hg : v = .gate → s.prep = .p0) :
      Step v s { s with tpc := .locked }
  | t1 (s : S) (h : s.prep ≠ .forked) (ht : s.tpc = .locked) :
      Step v s { s with present := true, bval := s.blob.getD 0, tpc := .copied }
  | t2 (s : S) (h : s.prep ≠ .forked) (ht : s.tpc = .copied) :
      Step v s { s with prot := true, tpc := if v = Variant.publishFirst then TPC.pub else TPC.rwd }
  | t3 (s : S) (h : s.prep ≠ .forked) (ht : s.tpc = .rwd) (hl : s.prep ≠ .storeLocked) :
      Step v s { s with tpc := .rel }
  | t3b (s : S) (h : s.prep ≠ .forked) (ht : s.tpc = .rel) :
      Step v s { s with blob := none, tpc := .cleared }
  | t4 (s : S) (h : s.prep ≠ .forked) (ht : s.tpc = .cleared) :
      Step v s { s with st := .active, tpc := .idle }
  | tpub (s : S) (h : s.prep ≠ .forked) (ht : s.tpc = .pub) :
      Step v s { s with blob := none, st := .active, tpc := .releasing }
  | trel (s : S) (h : s.prep ≠ .forked) (ht : s.tpc = .releasing)
      (hl : s.prep ≠ .storeLocked) :
      Step v s { s with tpc := .idle }
  -- fork prepare
  | scan (s : S) (h : s.prep = .p0) (ht : s.tpc = .idle) :
      Step v s { s with prep := .scanned,
                        prot := if s.st = .compressed then false else s.prot }
  | storeLock (s : S) (h : s.prep = .scanned) (hw : (v = .waitRestores ∨ v = .gate) → s.tpc = .idle) :
      Step v s { s with prep := .storeLocked }
  | fork (s : S) (h : s.prep = .storeLocked) : Step v s (forkChild v s)
  -- child
  | cw (s : S) (h : s.prep = .forked) (hr : s.cprot = true) :
      Step v s { s with cdata := s.cdata + 1, cbval := s.cdata + 1, cpresent := true }
  | cfault (s : S) (h : s.prep = .forked) (hr : s.cprot = false) :
      Step v s (if s.cst = .compressed then cRestore s (s.cblob.getD 0)
                else { s with cprot := true, cst := .active, cblob := none })
  | cpf (s : S) (b : Nat) (h : s.prep = .forked) (hc : s.cst = .compressed)
      (hb : s.cblob = some b) : Step v s (cRestore s b)
  | csettle (s : S) (h : s.prep = .forked) (hc : s.cst = .compressed) :
      Step v s (cRestore s (s.cblob.getD 0))

inductive Reachable (v : Variant) : S → Prop
  | init : Reachable v init
  | step {s t : S} : Reachable v s → Step v s t → Reachable v t

/-- The child's view is coherent. -/
structure ChildOK (s : S) : Prop where
  act  : s.cst = .active → s.cpresent = true ∧ s.cbval = s.cdata
  comp : s.cst = .compressed → s.cblob = some s.cdata ∧ s.cprot = false
  pos  : s.cdata ≠ 0

structure Inv (v : Variant) (s : S) : Prop where
  fixed  : v = .reconcile ∨ v = .waitRestores ∨ v = .gate
  p1 : s.st = .active → s.present = true ∧ s.prot = true ∧ s.bval = s.data ∧
         (s.tpc = .idle ∨ s.tpc = .releasing)
  p2 : s.tpc.lockHeld = true → s.st = .compressed
  p3 : s.st = .compressed →
         (s.tpc = .idle ∨ s.tpc = .locked ∨ (s.tpc = .copied ∧ s.prot = false)) →
         s.blob = some s.data
  p4 : (s.tpc = .rwd ∨ s.tpc = .rel ∨ (s.tpc = .copied ∧ s.prot = true)) → s.blob ≠ none
  p5 : s.tpc = .cleared → s.blob = none
  p6 : (s.tpc = .copied ∨ s.tpc = .rwd ∨ s.tpc = .rel ∨ s.tpc = .cleared) →
         s.present = true ∧ s.bval = s.data
  p7 : (s.tpc = .rwd ∨ s.tpc = .rel ∨ s.tpc = .cleared) → s.prot = true
  p8 : s.st = .compressed → (s.tpc = .idle ∨ s.tpc = .locked) → s.present = false
  p9 : s.prep ≠ .p0 → s.st = .compressed →
         (s.tpc = .idle ∨ s.tpc = .locked ∨ s.tpc = .copied) → s.prot = false
  p10 : s.data ≠ 0
  p11 : (v = .waitRestores ∨ v = .gate) → (s.prep = .storeLocked ∨ s.prep = .forked) → s.tpc = .idle
  p12 : s.tpc ≠ .pub ∧ s.tpc ≠ .releasing
  child : s.prep = .forked → ChildOK s

theorem inv_init (v : Variant) (hv : v = .reconcile ∨ v = .waitRestores ∨ v = .gate) : Inv v init := by
  refine ⟨hv, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_⟩ <;>
    simp [init, TPC.lockHeld]

/-- The fork step establishes ChildOK from the parent invariant. -/
theorem fork_ok (v : Variant) (s : S) (hi : Inv v s) (h : s.prep = .storeLocked) :
    ChildOK (forkChild v s) := by
  obtain ⟨hv, p1, p2, p3, p4, p5, p6, p7, p8, p9, p10, p11, p12, _⟩ := hi
  have hp0 : s.prep ≠ .p0 := by rw [h]; decide
  rcases hst : s.st with _ | _
  · -- active
    obtain ⟨hpr, _, hb, ht⟩ := p1 hst
    have hr : recon v s = false := by simp [recon, hst]
    refine ⟨?_, ?_, ?_⟩ <;> simp [forkChild, hr, hst, hpr, hb, p10]
  · -- compressed: case on T
    rcases htp : s.tpc with _ | _ | _ | _ | _ | _ | _ | _
    · have hb := p3 hst (Or.inl htp)
      have hp := p9 hp0 hst (Or.inl htp)
      have hr : recon v s = false := by simp [recon, htp, TPC.lockHeld]
      refine ⟨?_, ?_, ?_⟩ <;> simp [forkChild, hr, hst, hb, hp, p10]
    · have hb := p3 hst (Or.inr (Or.inl htp))
      have hp := p9 hp0 hst (Or.inr (Or.inl htp))
      have hr : recon v s = false := by simp [recon, hb, hp]
      refine ⟨?_, ?_, ?_⟩ <;> simp [forkChild, hr, hst, hb, hp, p10]
    · have hp := p9 hp0 hst (Or.inr (Or.inr htp))
      have hb := p3 hst (Or.inr (Or.inr ⟨htp, hp⟩))
      have hr : recon v s = false := by simp [recon, hb, hp]
      refine ⟨?_, ?_, ?_⟩ <;> simp [forkChild, hr, hst, hb, hp, p10]
    · -- rwd: only reconcile can be here (waitRestores: tpc = idle at fork)
      have hv' : v = .reconcile := by
        rcases hv with hv | hv | hv
        · exact hv
        · have := p11 (Or.inl hv) (Or.inl h); rw [htp] at this; cases this
        · have := p11 (Or.inr hv) (Or.inl h); rw [htp] at this; cases this
      obtain ⟨hpr, hbv⟩ := p6 (Or.inr (Or.inl htp))
      have hp := p7 (Or.inl htp)
      have hr : recon v s = true := by simp [recon, hv', htp, TPC.lockHeld, hst, hp, hpr]
      refine ⟨?_, ?_, ?_⟩ <;> simp [forkChild, hr, hpr, hbv, p10]
    · have hv' : v = .reconcile := by
        rcases hv with hv | hv | hv
        · exact hv
        · have := p11 (Or.inl hv) (Or.inl h); rw [htp] at this; cases this
        · have := p11 (Or.inr hv) (Or.inl h); rw [htp] at this; cases this
      obtain ⟨hpr, hbv⟩ := p6 (Or.inr (Or.inr (Or.inl htp)))
      have hp := p7 (Or.inr (Or.inl htp))
      have hr : recon v s = true := by simp [recon, hv', htp, TPC.lockHeld, hst, hp, hpr]
      refine ⟨?_, ?_, ?_⟩ <;> simp [forkChild, hr, hpr, hbv, p10]
    · have hv' : v = .reconcile := by
        rcases hv with hv | hv | hv
        · exact hv
        · have := p11 (Or.inl hv) (Or.inl h); rw [htp] at this; cases this
        · have := p11 (Or.inr hv) (Or.inl h); rw [htp] at this; cases this
      obtain ⟨hpr, hbv⟩ := p6 (Or.inr (Or.inr (Or.inr htp)))
      have hb := p5 htp
      have hr : recon v s = true := by simp [recon, hv', htp, TPC.lockHeld, hst, hb]
      refine ⟨?_, ?_, ?_⟩ <;> simp [forkChild, hr, hpr, hbv, p10]
    · exact absurd htp p12.1
    · exact absurd htp p12.2

theorem one_le_succ {x : Nat} (_h : x ≠ 0) : x + 1 ≠ 0 :=
  Nat.succ_ne_zero x

theorem inv_step (v : Variant) {s t : S} (hi : Inv v s) (hs : Step v s t) : Inv v t := by
  have hi0 := hi
  obtain ⟨hv, p1, p2, p3, p4, p5, p6, p7, p8, p9, p10, p11, p12, pc⟩ := hi
  cases hs with
  | write h hp hr =>
    refine ⟨hv, ?_, p2, ?_, p4, p5, ?_, p7, ?_, p9, one_le_succ p10, p11, p12,
            fun hf => absurd hf h⟩
    · intro ha; obtain ⟨a, b, _, d⟩ := p1 ha; exact ⟨a, b, rfl, d⟩
    · intro hc ht
      rcases ht with ht | ht | ⟨ht, hpf⟩
      · have := p8 hc (Or.inl ht); rw [hp] at this; cases this
      · have := p8 hc (Or.inr ht); rw [hp] at this; cases this
      · simp at hpf; rw [hr] at hpf; cases hpf
    · intro ht; exact ⟨hp, rfl⟩
    · intro hc ht; have := p8 hc ht; rw [hp] at this; cases this
  | compress h ha ht =>
    obtain ⟨hpr, hr, hb, _⟩ := p1 ha
    refine ⟨hv, fun c => by simp at c, ?_, ?_, ?_, ?_, ?_, ?_, fun _ => by simp, ?_, p10,
            ?_, ?_, ?_⟩ <;> simp_all [TPC.lockHeld]
  | t0 h hc hacc ht hw =>
    refine ⟨hv, ?_, fun _ => hc, ?_, ?_, ?_, ?_, ?_, ?_, ?_, p10, ?_, ?_, ?_⟩ <;>
      simp_all [TPC.lockHeld]
    all_goals first
      | exact p3 hc (Or.inl ht)
      | exact p8 hc (Or.inl ht)
      | (intro hp; exact p9 hp hc (Or.inl ht))
      | (intro hw' hs'; rcases hs' with hs' | hs'
         · exact absurd hs' (hw hw')
         · exact absurd hs' h)
  | t1 h ht =>
    have hc := p2 (by rw [ht]; rfl)
    have hb := p3 hc (Or.inr (Or.inl ht))
    have hp9 := p9
    refine ⟨hv, ?_, fun _ => hc, ?_, ?_, ?_, ?_, ?_, ?_, ?_, p10, ?_, ?_, ?_⟩ <;>
      simp_all [TPC.lockHeld]
  | t2 h ht =>
    have hc := p2 (by rw [ht]; rfl)
    have hv2 : (if v = Variant.publishFirst then TPC.pub else TPC.rwd) = .rwd := by
      rcases hv with hv | hv | hv <;> simp [hv]
    obtain ⟨hpr, hbv⟩ := p6 (Or.inl ht)
    have hbs : s.blob ≠ none := by
      cases hpr' : s.prot
      · rw [p3 hc (Or.inr (Or.inr ⟨ht, hpr'⟩))]; simp
      · exact p4 (Or.inr (Or.inr ⟨ht, hpr'⟩))
    refine ⟨hv, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, p10, ?_, ?_, ?_⟩ <;>
      simp_all [TPC.lockHeld]
  | t3 h ht hl =>
    have hc := p2 (by rw [ht]; rfl)
    refine ⟨hv, ?_, fun _ => hc, ?_, ?_, ?_, ?_, ?_, ?_, ?_, p10, ?_, ?_, ?_⟩ <;>
      simp_all [TPC.lockHeld]
  | t3b h ht =>
    have hc := p2 (by rw [ht]; rfl)
    refine ⟨hv, ?_, fun _ => hc, ?_, ?_, ?_, ?_, ?_, ?_, ?_, p10, ?_, ?_, ?_⟩ <;>
      simp_all [TPC.lockHeld]
  | t4 h ht =>
    obtain ⟨hpr, hbv⟩ := p6 (Or.inr (Or.inr (Or.inr ht)))
    have hp := p7 (Or.inr (Or.inr ht))
    refine ⟨hv, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, p10, ?_, ?_, ?_⟩ <;>
      simp_all [TPC.lockHeld]
  | tpub h ht => exact absurd ht p12.1
  | trel h ht hl => exact absurd ht p12.2
  | scan h ht =>
    refine ⟨hv, ?_, p2, ?_, ?_, ?_, ?_, ?_, ?_, ?_, p10, ?_, p12, ?_⟩
    · intro ha; obtain ⟨a, b, c, d⟩ := p1 ha
      have hne : s.st ≠ .compressed := by rw [ha]; decide
      simp [hne, a, b, c, d]
    · intro hc ht'; exact p3 hc (by simp at ht'; rcases ht' with x | x | ⟨x, _⟩ <;> simp_all)
    · intro ht'; simp at ht'; rcases ht' with x | x | ⟨x, _⟩ <;> simp_all
    · intro ht'; exact p5 ht'
    · intro ht'; exact p6 ht'
    · intro ht'; simp at ht'; rcases ht' with x | x | x <;> simp_all
    · exact p8
    · intro _ hc _; simp only at hc; simp [hc]
    · intro _ hs'; simp at hs'
    · intro hf; simp at hf
  | storeLock h hw =>
    refine ⟨hv, p1, p2, p3, p4, p5, p6, p7, p8, ?_, p10, ?_, p12, ?_⟩
    · intro _ hc ht'; exact p9 (by rw [h]; decide) hc ht'
    · intro hw' _; exact hw hw'
    · intro hf; simp at hf
  | fork h =>
    have hc := fork_ok v s hi0 h
    refine ⟨hv, p1, p2, p3, p4, p5, p6, p7, p8, ?_, p10, ?_, p12, fun _ => hc⟩
    · intro _ hcs ht'; exact p9 (by rw [h]; decide) hcs ht'
    · intro hw' _; exact p11 hw' (Or.inl h)
  | cw h hr =>
    obtain ⟨ca, cc, cp⟩ := pc h
    have hact : s.cst = .active := by
      cases hcs : s.cst
      · rfl
      · have := (cc hcs).2; rw [hr] at this; cases this
    refine ⟨hv, p1, p2, p3, p4, p5, p6, p7, p8, p9, p10, p11, p12, fun _ => ?_⟩
    exact ⟨fun _ => ⟨rfl, rfl⟩, fun c => by simp [hact] at c, one_le_succ cp⟩
  | cfault h hr =>
    obtain ⟨ca, cc, cp⟩ := pc h
    by_cases hcs : s.cst = .compressed
    · have hb := (cc hcs).1
      rw [if_pos hcs, hb]
      exact ⟨hv, p1, p2, p3, p4, p5, p6, p7, p8, p9, p10, p11, p12,
             fun _ => ⟨fun _ => ⟨rfl, rfl⟩, fun c => by simp [cRestore] at c, cp⟩⟩
    · have hact : s.cst = .active := by
        cases h2 : s.cst
        · rfl
        · exact absurd h2 hcs
      rw [if_neg hcs]
      exact ⟨hv, p1, p2, p3, p4, p5, p6, p7, p8, p9, p10, p11, p12,
             fun _ => ⟨fun _ => ca hact, fun c => by simp at c, cp⟩⟩
  | cpf b h hc hb =>
    obtain ⟨ca, cc, cp⟩ := pc h
    have := (cc hc).1; rw [hb] at this
    refine ⟨hv, p1, p2, p3, p4, p5, p6, p7, p8, p9, p10, p11, p12, fun _ => ?_⟩
    exact ⟨fun _ => ⟨rfl, by simp [cRestore]; injection this⟩, fun c => by simp [cRestore] at c, cp⟩
  | csettle h hc =>
    obtain ⟨ca, cc, cp⟩ := pc h
    have := (cc hc).1
    refine ⟨hv, p1, p2, p3, p4, p5, p6, p7, p8, p9, p10, p11, p12, fun _ => ?_⟩
    exact ⟨fun _ => ⟨rfl, by simp [cRestore, this]⟩, fun c => by simp [cRestore] at c, cp⟩

theorem reachable_inv (v : Variant) (hv : v = .reconcile ∨ v = .waitRestores ∨ v = .gate) {s : S}
    (h : Reachable v s) : Inv v s := by
  induction h with
  | init => exact inv_init v hv
  | step _ hs ih => exact inv_step v ih hs

/-- ChildCoherent ∧ NoMissingLiveInChild ∧ ChildNoZero. -/
def ChildSafe (s : S) : Prop :=
  s.prep = .forked → s.cprot = true → s.cpresent = true ∧ s.cbval = s.cdata ∧ s.cbval ≠ 0

theorem child_safe_of_inv (v : Variant) (s : S) (hi : Inv v s) : ChildSafe s := by
  intro hf hr
  obtain ⟨ca, cc, cp⟩ := hi.child hf
  cases hcs : s.cst
  · obtain ⟨a, b⟩ := ca hcs
    refine ⟨a, b, ?_⟩
    rw [b]; intro h0; rw [h0] at cp; exact absurd cp (by decide)
  · have := (cc hcs).2; rw [hr] at this; cases this

theorem reconcile_safe {s : S} (h : Reachable .reconcile s) : ChildSafe s :=
  child_safe_of_inv _ s (reachable_inv _ (Or.inl rfl) h)

theorem waitRestores_safe {s : S} (h : Reachable .waitRestores s) : ChildSafe s :=
  child_safe_of_inv _ s (reachable_inv _ (Or.inr (Or.inl rfl)) h)

/-- The shipped fix (fix/fork-restore-window b1ecca3, util/fork_gate.h): the
    gate closes before the prepare does anything else, so a gated restore
    starts only while `prep = p0` (`Step.t0`'s `hg`), and the prepare waits
    for in-flight sections before taking the store locks (`storeLock`'s
    `hw`). -/
theorem gate_safe {s : S} (h : Reachable .gate s) : ChildSafe s :=
  child_safe_of_inv _ s (reachable_inv _ (Or.inr (Or.inr rfl)) h)

-- ── Counterexamples ────────────────────────────────────────────────────────

/-- Common prefix: compress, fork prepare scans (protects P), T faults and
    restores P: bytes in place, RW, state still COMPRESSED. -/
def q1 : S := { init with st := .compressed, blob := some init.bval, present := false }
def q2 : S := { q1 with prep := .scanned, prot := false }
def q3 : S := { q2 with tpc := .locked }
def q4 : S := { q3 with present := true, bval := q3.blob.getD 0, tpc := .copied }

theorem reach_q4 (v : Variant) (hng : v ≠ .gate) : Reachable v q4 := by
  have h1 : Reachable v q1 := .step .init (Step.compress _ rfl rfl rfl)
  have h2 : Reachable v q2 := .step h1 (Step.scan _ rfl rfl)
  have h3 : Reachable v q3 :=
    .step h2 (Step.t0 _ (by decide) rfl (Or.inl rfl) rfl (fun _ => by decide) (fun e => absurd e hng))
  exact .step h3 (Step.t1 _ (by decide) rfl)

/-- master / publishFirst: T is past mprotect RW (blocked on the shard lock /
    about to publish), the prepare takes the store locks, fork(), the child
    writes P, a child prefetch restores P from the stale blob. -/
def staleTrace (v : Variant) : S :=
  let q5 : S := { q4 with prot := true, tpc := if v = Variant.publishFirst then TPC.pub else TPC.rwd }
  let q6 : S := { q5 with prep := .storeLocked }
  let q7 : S := forkChild v q6
  let q8 : S := { q7 with cdata := q7.cdata + 1, cbval := q7.cdata + 1, cpresent := true }
  cRestore q8 1

theorem stale_reachable (v : Variant) (hv : v = .master ∨ v = .publishFirst) :
    Reachable v (staleTrace v) := by
  have h5 := Reachable.step (reach_q4 v (by rcases hv with rfl | rfl <;> decide)) (Step.t2 _ (by decide) rfl)
  have h6 := Reachable.step h5 (Step.storeLock _ rfl (by rcases hv with hv | hv <;> simp [hv]))
  have h7 := Reachable.step h6 (Step.fork _ rfl)
  rcases hv with rfl | rfl
  · have h8 := Reachable.step h7 (Step.cw _ rfl rfl)
    exact Reachable.step h8 (Step.cpf _ 1 rfl rfl rfl)
  · have h8 := Reachable.step h7 (Step.cw _ rfl rfl)
    exact Reachable.step h8 (Step.cpf _ 1 rfl rfl rfl)

theorem stale_bad (v : Variant) (hv : v = .master ∨ v = .publishFirst) :
    ¬ ChildSafe (staleTrace v) := by
  intro hs
  have := (hs rfl rfl).2.1
  rcases hv with rfl | rfl <;> exact absurd this (by decide)

theorem master_violates_stale :
    ∃ s, Reachable .master s ∧ ¬ ChildSafe s :=
  ⟨_, stale_reachable .master (Or.inl rfl), stale_bad .master (Or.inl rfl)⟩

theorem publishFirst_violates :
    ∃ s, Reachable .publishFirst s ∧ ¬ ChildSafe s :=
  ⟨_, stale_reachable .publishFirst (Or.inr rfl), stale_bad .publishFirst (Or.inr rfl)⟩

/-- master: T got past releaseBlob and cleared the entry before the store
    locks were taken... then the prepare takes them and fork() lands before
    ACTIVE; the child's settlePinned restore decompresses the empty entry as
    the zero page. -/
def zeroTrace : S :=
  let q5 : S := { q4 with prot := true, tpc := .rwd }
  let q6 : S := { q5 with tpc := .rel }
  let q7 : S := { q6 with blob := none, tpc := .cleared }
  let q8 : S := { q7 with prep := .storeLocked }
  let q9 : S := forkChild .master q8
  cRestore q9 (q9.cblob.getD 0)

theorem master_violates_zero : ∃ s, Reachable .master s ∧ ¬ ChildSafe s := by
  refine ⟨zeroTrace, ?_, ?_⟩
  · have h5 := Reachable.step (reach_q4 .master (by decide)) (Step.t2 _ (by decide) rfl)
    have h6 := Reachable.step h5 (Step.t3 _ (by decide) rfl (by decide))
    have h7 := Reachable.step h6 (Step.t3b _ (by decide) rfl)
    have h8 := Reachable.step h7 (Step.storeLock _ rfl (by decide))
    have h9 := Reachable.step h8 (Step.fork _ rfl)
    exact Reachable.step h9 (Step.csettle _ rfl (by simp [forkChild, recon, q4, q3, q2, q1]))
  · intro hs
    have := (hs rfl rfl).2.2
    simp [zeroTrace, cRestore, forkChild, recon, q4, q3, q2, q1] at this

end SmashForkRestore

#print axioms SmashForkRestore.reconcile_safe
#print axioms SmashForkRestore.waitRestores_safe
#print axioms SmashForkRestore.gate_safe
#print axioms SmashForkRestore.master_violates_stale
#print axioms SmashForkRestore.master_violates_zero
#print axioms SmashForkRestore.publishFirst_violates

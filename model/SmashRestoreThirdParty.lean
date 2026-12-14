/-
  Lean 4 companion to model/SmashRestoreThirdParty.tla.

  A COMPRESSED page is restored by a THIRD PARTY (prefetch, the kill-switch
  drain makeInert, the shutdown drain, the futex-waiter scan, or another
  thread's fault handler) holding only the per-page lock, while the page's
  owner does plain loads/stores with no lock. Restorers are serialized by
  the page lock, so one restorer `phase` suffices; the owner's own fault
  restore is atomic here (its window is the restorers').

  Variants (restorePageContents, compressor_thread.h ~5307-5404 at 84f0bb9,
  plus PR #156):
    split   : commitPages (mprotect RW), then memcpy   -- macOS on master,
              Linux fallback                            -> VIOLATED
    procmem : populate while PROT_NONE, then mprotect RW (Linux
              /proc/self/mem; PR #156 alias-write, whose mprotect may fail:
              then the page stays COMPRESSED and re-faults)  -> SAFE
    swap    : atomically install a privately built page (UFFDIO_COPY;
              private-page swap)                             -> SAFE

  The frame's content while inaccessible is arbitrary (`compress z`): it
  covers both a kept frame (macOS, measured) and a dropped one (zeros).

  Results: `reachable_safe` (procmem, swap): an accessible page always holds
  the owner's logical value, and a COMPRESSED page's blob does.
  `split_violates`: a reachable state where the page is accessible and holds
  a value other than the owner's last store (the store was overwritten).
-/

namespace SmashRestoreThirdParty

inductive Variant where
  | split | procmem | swap
  deriving DecidableEq, Repr

inductive Phase where
  | idle        -- no restorer on the page
  | locked      -- a restorer holds the page lock
  | protected_  -- split: page made PROT_RW, bytes not yet copied
  | written     -- procmem/alias: bytes in place, page still PROT_NONE
  deriving DecidableEq, Repr

structure State where
  compressed : Bool     -- page state COMPRESSED (else ACTIVE)
  rw         : Bool     -- page accessible (PROT_RW)
  frame      : Int      -- what an access to the page reads
  logical    : Int      -- the owner's last store (or the restored value)
  blob       : Int
  phase      : Phase

def init : State :=
  { compressed := false, rw := true, frame := 1, logical := 1, blob := 0, phase := .idle }

inductive Step (v : Variant) : State → State → Prop
  -- compressor (compress-side ordering assumed correct): blob := logical,
  -- PROT_NONE, frame kept or dropped (arbitrary z)
  | compress (s : State) (z : Int) (h1 : s.compressed = false) (h2 : s.phase = .idle) :
      Step v s { s with compressed := true, rw := false, blob := s.logical, frame := z }
  -- owner: plain store on an accessible page
  | store (s : State) (n : Int) (h : s.rw = true) :
      Step v s { s with frame := n, logical := n }
  -- owner faults on an inaccessible page; waits for the lock; restores
  | ownerFault (s : State) (h1 : s.compressed = true) (h2 : s.phase = .idle) :
      Step v s { s with compressed := false, rw := true, frame := s.blob }
  -- third-party restorer
  | rLock (s : State) (h1 : s.compressed = true) (h2 : s.phase = .idle) :
      Step v s { s with phase := .locked }
  | splitProtect (s : State) (hv : v = .split) (h : s.phase = .locked) :
      Step v s { s with rw := true, phase := .protected_ }
  | splitCopy (s : State) (h : s.phase = .protected_) :
      Step v s { s with frame := s.blob, compressed := false, phase := .idle }
  | pmWrite (s : State) (hv : v = .procmem) (h : s.phase = .locked) :
      Step v s { s with frame := s.blob, phase := .written }
  | pmUnprot (s : State) (h : s.phase = .written) :
      Step v s { s with rw := true, compressed := false, phase := .idle }
  | pmUnprotFail (s : State) (h : s.phase = .written) :     -- #156: mprotect failed
      Step v s { s with phase := .idle }                    -- stays COMPRESSED
  | swapInstall (s : State) (hv : v = .swap) (h : s.phase = .locked) :
      Step v s { s with frame := s.blob, rw := true, compressed := false, phase := .idle }

inductive Reachable (v : Variant) : State → Prop
  | init : Reachable v init
  | step {s t : State} : Reachable v s → Step v s t → Reachable v t

structure Inv (v : Variant) (s : State) : Prop where
  rw_ok      : s.rw = true → s.frame = s.logical
  comp_ok    : s.compressed = true → s.rw = false ∧ s.blob = s.logical
  written_ok : s.phase = .written → s.frame = s.blob
  phase_ok   : s.phase ≠ .idle → s.compressed = true
  no_split   : v ≠ .split → s.phase ≠ .protected_

theorem inv_init (v : Variant) : Inv v init :=
  ⟨fun _ => rfl, fun h => by simp [init] at h, fun h => by simp [init] at h,
   fun h => by simp [init] at h, fun _ h => by simp [init] at h⟩

theorem inv_step (v : Variant) (hv : v ≠ .split) {s t : State}
    (hi : Inv v s) (hs : Step v s t) : Inv v t := by
  obtain ⟨hrw, hc, hw, hp, hns⟩ := hi
  cases hs with
  | compress z h1 h2 =>
    exact ⟨fun h => by simp at h, fun _ => ⟨rfl, rfl⟩, fun h => by simp [h2] at h,
           fun _ => rfl, fun _ h => by simp [h2] at h⟩
  | store n h =>
    refine ⟨fun _ => rfl, ?_, ?_, ?_, fun _ => hns hv⟩
    · intro c; have := (hc c).1; rw [h] at this; cases this
    · intro hph; have := (hc (hp (by rw [hph]; simp))).1; rw [h] at this; cases this
    · intro hph; have := (hc (hp hph)).1; rw [h] at this; cases this
  | ownerFault h1 h2 =>
    exact ⟨fun _ => (hc h1).2, fun h => by simp at h, fun h => by simp [h2] at h,
           fun h => by simp [h2] at h, fun _ h => by simp [h2] at h⟩
  | rLock h1 h2 =>
    exact ⟨hrw, hc, fun h => by simp at h, fun _ => h1, fun _ h => by simp at h⟩
  | splitProtect hv' h => exact absurd hv' hv
  | splitCopy h => exact absurd h (hns hv)
  | pmWrite hv' h =>
    have hcomp := hp (by rw [h]; simp)
    refine ⟨fun r => ?_, hc, fun _ => rfl, fun _ => hcomp, fun _ h => by simp at h⟩
    have := (hc hcomp).1; simp only at r; rw [r] at this; cases this
  | pmUnprot h =>
    have hcomp := hp (by rw [h]; simp)
    exact ⟨fun _ => (hw h).trans (hc hcomp).2, fun c => by simp at c,
           fun c => by simp at c, fun c => by simp at c, fun _ c => by simp at c⟩
  | pmUnprotFail h =>
    exact ⟨hrw, hc, fun c => by simp at c, fun c => by simp at c, fun _ c => by simp at c⟩
  | swapInstall hv' h =>
    have hcomp := hp (by rw [h]; simp)
    exact ⟨fun _ => (hc hcomp).2, fun c => by simp at c, fun c => by simp at c,
           fun c => by simp at c, fun _ c => by simp at c⟩

theorem reachable_inv (v : Variant) (hv : v ≠ .split) {s : State}
    (h : Reachable v s) : Inv v s := by
  induction h with
  | init => exact inv_init v
  | step _ hs ih => exact inv_step v hv ih hs

/-- procmem / alias-write (#156) / swap: an accessible page always reads the
    owner's last store, and a COMPRESSED page's blob is it. -/
theorem reachable_safe (v : Variant) (hv : v ≠ .split) {s : State} (h : Reachable v s) :
    (s.rw = true → s.frame = s.logical) ∧ (s.compressed = true → s.blob = s.logical) :=
  let i := reachable_inv v hv h
  ⟨i.rw_ok, fun c => (i.comp_ok c).2⟩

theorem procmem_safe {s : State} (h : Reachable .procmem s) :
    (s.rw = true → s.frame = s.logical) ∧ (s.compressed = true → s.blob = s.logical) :=
  reachable_safe .procmem (by decide) h

theorem swap_safe {s : State} (h : Reachable .swap s) :
    (s.rw = true → s.frame = s.logical) ∧ (s.compressed = true → s.blob = s.logical) :=
  reachable_safe .swap (by decide) h

/-- split (macOS on master): compress, a third party locks and mprotects RW,
    the owner stores 5 (no fault), the memcpy overwrites it with the blob. -/
theorem split_violates :
    ∃ s : State, Reachable .split s ∧ s.rw = true ∧ s.frame ≠ s.logical := by
  let s1 : State := { init with compressed := true, rw := false, blob := init.logical, frame := 1 }
  let s2 : State := { s1 with phase := .locked }
  let s3 : State := { s2 with rw := true, phase := .protected_ }
  let s4 : State := { s3 with frame := 5, logical := 5 }
  let s5 : State := { s4 with frame := s4.blob, compressed := false, phase := .idle }
  have r1 : Reachable .split s1 := .step .init (Step.compress _ 1 rfl rfl)
  have r2 : Reachable .split s2 := .step r1 (Step.rLock _ rfl rfl)
  have r3 : Reachable .split s3 := .step r2 (Step.splitProtect _ rfl rfl)
  have r4 : Reachable .split s4 := .step r3 (Step.store _ 5 rfl)
  have r5 : Reachable .split s5 := .step r4 (Step.splitCopy _ rfl)
  exact ⟨s5, r5, rfl, by decide⟩

end SmashRestoreThirdParty

#print axioms SmashRestoreThirdParty.procmem_safe
#print axioms SmashRestoreThirdParty.swap_safe
#print axioms SmashRestoreThirdParty.split_violates

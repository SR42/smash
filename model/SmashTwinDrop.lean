/-
  Lean 4 companion to model/SmashTwinDrop.tla.

  An external page's reclaim MOVEs its frame into the twin scratch (registered
  on ext_uffd_, the uffd with EVENT_REMOVE / REMAP / UNMAP), verifies it, then
  frees the twin's frame. How it is freed (compressor_thread.h, dropTwin):

    event:      madvise of the registered twin (master): a REMOVE event; every
                ext ioctl fails EAGAIN until it is read.
    unreg:      UNREGISTER the range, madvise (no event), REGISTER again; the
                REGISTER may fail (nondeterministic `b`), and a MOVE that
                finds the twin unregistered (EINVAL) registers it again.
    scratch:    unreg, but a MOVE that finds the twin unregistered goes to the
                plain scratch on the event-less uffd_ (no EAGAIN).
    async:      the frame is freed out of line, by another thread, whenever.
    readerskip: event, but the reader read()s without the gate while a twin
                drop is in flight.

  Abstraction (coarser than the TLA+ model): the kernel's event count
  (mmap_changing) is "some event unread" (`mmc`), and the reader's read()
  also wakes the blocked madvise / mremap. One page; `live` is its data;
  `comp` = smash holds it compressed (MISSING). A raw mremap makes smash's
  index stale (`stale`) until the reader's re-key; a MOVE at the stale address
  takes a foreign frame (`theft`). A raw DONTNEED of the compressed page is
  read by the reader, which flags it removed_ in the same exclusive section
  (`discRead`: the read happened, so a restore must give zero).

  Results (no `sorry`; `#print axioms` at the end):
    * `unreg_safe`:        unreg (with failing re-registers), every reachable
                           state: no foreign theft, no lost write, no stale
                           restore, and no restore ever meets EAGAIN because
                           of smash's own twin drop (no twin event at all).
    * `event_stall`:       master: a restore meets EAGAIN while the only
                           unread event is smash's own twin drop.
    * `scratch_theft`:     scratch steals a foreign frame.
    * `async_lost`:        async loses the page's data.
    * `readerskip_stale`:  readerskip restores the pre-discard data.
-/

namespace SmashTwinDrop

inductive V where
  | event | unreg | scratch | async | readerskip
  deriving DecidableEq, Repr

inductive C where
  | idle | moved | back | drop | dwait | rereg2
  deriving DecidableEq, Repr

structure S where
  treg : Bool          -- the twin is registered on ext_uffd_
  twin : Option Nat    -- the frame in the twin
  c : C                -- the compressor
  live : Nat           -- the page's data
  comp : Bool          -- compressed (smash holds it)
  twinEv : Bool        -- a REMOVE event of a twin drop is unread
  appEv : Bool         -- a raw mremap's REMAP event is unread
  stale : Bool         -- smash's index is stale (moved, not re-keyed)
  discEv : Bool        -- a raw DONTNEED's REMOVE event is unread
  removed : Bool       -- removed_
  pendFlag : Bool      -- read but not yet flagged (readerskip)
  discRead : Bool      -- ghost: a discard of the compressed page was read
  theft : Bool
  lost : Bool
  stall : Bool
  staleRead : Bool
  deriving Repr

def mmc (s : S) : Bool := s.twinEv || s.appEv || s.discEv

def FV : Nat := 77

def init : S :=
  { treg := true, twin := none, c := .idle, live := 1, comp := false,
    twinEv := false, appEv := false, stale := false, discEv := false,
    removed := false, pendFlag := false, discRead := false,
    theft := false, lost := false, stall := false, staleRead := false }

inductive Step (v : V) : S → S → Prop
  | store (s : S) (n : Nat) (h : s.c = .idle) (hc : s.comp = false) :
      Step v s { s with live := n }
  | remap (s : S) (h : s.appEv = false) : Step v s { s with appEv := true, stale := true }
  -- read() under the gate: re-key, flag the discarded page, wake the issuers
  | read (s : S) (h : mmc s = true) (hv : ¬ (v = .readerskip ∧ s.twinEv = true)) :
      Step v s { s with appEv := false, stale := false, twinEv := false, discEv := false,
                        removed := s.removed || s.discEv, discRead := s.discRead || s.discEv }
  -- readerskip: read() without the gate; the flag comes later
  | readSkip (s : S) (hv : v = .readerskip) (ht : s.twinEv = true) :
      Step v s { s with appEv := false, stale := false, twinEv := false, discEv := false,
                        pendFlag := s.pendFlag || s.discEv, discRead := s.discRead || s.discEv }
  | flag (s : S) (h : s.pendFlag = true) : Step v s { s with removed := true, pendFlag := false }
  -- MOVE out into the registered twin, issued on ext_uffd_ (mmc = 0)
  | moveOut (s : S) (h : s.c = .idle) (hm : mmc s = false) (ht : s.treg = true)
      (hn : s.twin = none) (hc : s.comp = false) :
      Step v s { s with twin := if s.stale then some FV else some s.live,
                        theft := s.theft || s.stale, c := .moved }
  -- EINVAL (twin unregistered): REGISTER it again (may fail), retry later
  | moveEinval (s : S) (b : Bool) (h : s.c = .idle) (hm : mmc s = false) (ht : s.treg = false)
      (hv : v ≠ .scratch) : Step v s { s with treg := b }
  -- scratch: the MOVE on uffd_ (no EAGAIN) into the plain scratch
  | movePlain (s : S) (hv : v = .scratch) (h : s.c = .idle) (ht : s.treg = false)
      (hn : s.twin = none) (hc : s.comp = false) :
      Step v s { s with twin := if s.stale then some FV else some s.live,
                        theft := s.theft || s.stale, c := .moved }
  | commit (s : S) (h : s.c = .moved) : Step v s { s with c := .drop, comp := true }
  | mismatch (s : S) (h : s.c = .moved) : Step v s { s with c := .back }
  -- MOVE back (gated, mmc = 0): the twin's frame into the page
  | back (s : S) (h : s.c = .back) (hm : mmc s = false) :
      Step v s { s with live := s.twin.getD 0, lost := s.lost || decide (s.twin ≠ some s.live),
                        twin := none, c := .drop }
  | dropEv (s : S) (h : s.c = .drop) (hv : v = .event ∨ v = .readerskip) :
      Step v s { s with twinEv := true, c := .dwait }
  | dropWake (s : S) (h : s.c = .dwait) (ht : s.twinEv = false) :
      Step v s { s with twin := none, c := .idle }
  | dropUnreg (s : S) (h : s.c = .drop) (hv : v = .unreg ∨ v = .scratch) :
      Step v s { s with treg := false, twin := none, c := .rereg2 }
  | reg2 (s : S) (b : Bool) (h : s.c = .rereg2) : Step v s { s with treg := b, c := .idle }
  | dropAsync (s : S) (h : s.c = .drop) (hv : v = .async) : Step v s { s with c := .idle }
  | xdrop (s : S) (hv : v = .async) : Step v s { s with twin := none }
  | discBegin (s : S) (h : s.comp = true) (hd : s.discEv = false) : Step v s { s with discEv := true }
  -- a fault restores the compressed page (gated, mmc = 0)
  | restore (s : S) (h : s.comp = true) (hm : mmc s = false) :
      Step v s { s with comp := false, removed := false, discRead := false,
                        live := if s.removed then 0 else s.live,
                        staleRead := s.staleRead || (s.discRead && !s.removed) }
  -- the restore meets EAGAIN: a stall if only smash's own twin drop is unread
  | restoreAgain (s : S) (h : s.comp = true) (hm : mmc s = true) :
      Step v s { s with stall := s.stall || (s.twinEv && !s.appEv && !s.discEv) }

inductive Reachable (v : V) : S → Prop
  | init : Reachable v init
  | step {s t : S} : Reachable v s → Step v s t → Reachable v t

/-- The inductive invariant of the unreg drop. -/
structure Inv (s : S) : Prop where
  staleEv : s.stale = true → s.appEv = true
  noTwinEv : s.twinEv = false
  noTheft : s.theft = false
  noLost : s.lost = false
  noStall : s.stall = false
  noStaleRead : s.staleRead = false
  noPend : s.pendFlag = false
  flagged : s.discRead = true → s.removed = true
  held : (s.c = .moved ∨ s.c = .back) → s.twin = some s.live ∧ s.comp = false
  noWait : s.c ≠ .dwait

theorem inv_init : Inv init := by
  constructor <;> simp [init]

theorem inv_step {s t : S} (hi : Inv s) (hs : Step .unreg s t) : Inv t := by
  obtain ⟨i1, i2, i3, i4, i5, i6, i7, i8, i9, i10⟩ := hi
  cases hs with
  | store n h hc =>
    exact ⟨i1, i2, i3, i4, i5, i6, i7, i8, fun hh => by simp [h] at hh, by simp [h]⟩
  | remap h => exact ⟨fun _ => rfl, i2, i3, i4, i5, i6, i7, i8, i9, i10⟩
  | read h hv =>
    refine ⟨(fun hh => nomatch hh), rfl, i3, i4, i5, i6, i7, ?_, i9, i10⟩
    intro hd
    simp only [Bool.or_eq_true] at hd ⊢
    rcases hd with hd | hd
    · exact Or.inl (i8 hd)
    · exact Or.inr hd
  | readSkip hv => exact absurd hv (by decide)
  | flag h => rw [i7] at h; exact nomatch h
  | moveOut h hm ht hn hc =>
    have hst : s.stale = false := by
      cases hs : s.stale
      · rfl
      · have := i1 hs; simp [mmc, this] at hm
    refine ⟨i1, i2, by simp [hst, i3], i4, i5, i6, i7, i8, fun _ => ⟨by simp [hst], hc⟩, by simp⟩
  | moveEinval b h hm ht hv =>
    exact ⟨i1, i2, i3, i4, i5, i6, i7, i8, fun hh => by simp [h] at hh, by simp [h]⟩
  | movePlain hv => exact absurd hv (by decide)
  | commit h => exact ⟨i1, i2, i3, i4, i5, i6, i7, i8, fun hh => by simp at hh, by simp⟩
  | mismatch h =>
    exact ⟨i1, i2, i3, i4, i5, i6, i7, i8, fun _ => i9 (Or.inl h), by simp⟩
  | back h hm =>
    have ⟨htw, _⟩ := i9 (Or.inr h)
    exact ⟨i1, i2, i3, by simp [i4, htw], i5, i6, i7, i8, fun hh => by simp at hh, by simp⟩
  | dropEv h hv => simp at hv
  | dropWake h => exact absurd h i10
  | dropUnreg h hv => exact ⟨i1, i2, i3, i4, i5, i6, i7, i8, fun hh => by simp at hh, by simp⟩
  | reg2 b h => exact ⟨i1, i2, i3, i4, i5, i6, i7, i8, fun hh => by simp at hh, by simp⟩
  | dropAsync h hv => exact absurd hv (by decide)
  | xdrop hv => exact absurd hv (by decide)
  | discBegin h hd =>
    exact ⟨i1, i2, i3, i4, i5, i6, i7, i8, fun hh => absurd h (by simp [(i9 hh).2]), i10⟩
  | restore h hm =>
    refine ⟨i1, i2, i3, i4, i5, ?_, i7, (fun hh => nomatch hh), ?_, i10⟩
    · cases hd : s.discRead
      · simp [i6]
      · simp [i6, i8 hd]
    · intro hh; exact absurd h (by simp [(i9 hh).2])
  | restoreAgain h hm =>
    exact ⟨i1, i2, i3, i4, by simp [i5, i2], i6, i7, i8, i9, i10⟩

theorem reachable_inv {s : S} (h : Reachable .unreg s) : Inv s := by
  induction h with
  | init => exact inv_init
  | step _ hs ih => exact inv_step ih hs

/-- The fix: no foreign theft, no lost write, no stale restore, and no
    restore ever stalls on smash's own twin drop. -/
theorem unreg_safe {s : S} (h : Reachable .unreg s) :
    s.theft = false ∧ s.lost = false ∧ s.staleRead = false ∧ s.stall = false :=
  let i := reachable_inv h
  ⟨i.noTheft, i.noLost, i.noStaleRead, i.noStall⟩

/-- Master: reclaim, commit, the twin drop's event is unread, and a restore
    of the page meets EAGAIN with no other event pending. -/
theorem event_stall : ∃ s : S, Reachable .event s ∧ s.stall = true := by
  let s1 : S := { init with twin := some 1, theft := false, c := .moved }
  let s2 : S := { s1 with c := .drop, comp := true }
  let s3 : S := { s2 with twinEv := true, c := .dwait }
  let s4 : S := { s3 with stall := true }
  have r : Reachable .event s4 :=
    .step (.step (.step (.step .init
      (Step.moveOut init rfl rfl rfl rfl rfl)) (Step.commit s1 rfl))
      (Step.dropEv s2 rfl (Or.inl rfl))) (Step.restoreAgain s3 rfl rfl)
  exact ⟨s4, r, rfl⟩

/-- scratch: a re-register fails; after a raw mremap (not yet re-keyed) the
    next MOVE goes to the plain scratch at the stale address. -/
theorem scratch_theft : ∃ s : S, Reachable .scratch s ∧ s.theft = true := by
  let s1 : S := { init with twin := some 1, theft := false, c := .moved }
  let s2 : S := { s1 with c := .drop, comp := true }
  let s3 : S := { s2 with treg := false, twin := none, c := .rereg2 }
  let s4 : S := { s3 with treg := false, c := .idle }
  let s5 : S := { s4 with comp := false, removed := false, discRead := false, live := 1,
                          staleRead := false }
  let s6 : S := { s5 with appEv := true, stale := true }
  let s7 : S := { s6 with twin := some FV, theft := true, c := .moved }
  have r : Reachable .scratch s7 :=
    .step (.step (.step (.step (.step (.step (.step .init
      (Step.moveOut init rfl rfl rfl rfl rfl)) (Step.commit s1 rfl))
      (Step.dropUnreg s2 rfl (Or.inr rfl))) (Step.reg2 s3 false rfl))
      (Step.restore s4 rfl rfl)) (Step.remap s5 rfl))
      (Step.movePlain s6 rfl rfl rfl rfl rfl)
  exact ⟨s7, r, rfl⟩

/-- async: the twin's frame is freed before the verify's MOVE back. -/
theorem async_lost : ∃ s : S, Reachable .async s ∧ s.lost = true := by
  let s1 : S := { init with twin := some 1, theft := false, c := .moved }
  let s2 : S := { s1 with twin := none }
  let s3 : S := { s2 with c := .back }
  let s4 : S := { s3 with live := 0, lost := true, twin := none, c := .drop }
  have r : Reachable .async s4 :=
    .step (.step (.step (.step .init
      (Step.moveOut init rfl rfl rfl rfl rfl)) (Step.xdrop s1 rfl))
      (Step.mismatch s2 rfl)) (Step.back s3 rfl rfl)
  exact ⟨s4, r, rfl⟩

/-- readerskip: a raw DONTNEED of the compressed page is read without the
    gate (a twin drop was in flight); the restore runs before the flag and
    copies the pre-discard data. -/
theorem readerskip_stale : ∃ s : S, Reachable .readerskip s ∧ s.staleRead = true := by
  let s1 : S := { init with twin := some 1, theft := false, c := .moved }
  let s2 : S := { s1 with c := .drop, comp := true }
  let s3 : S := { s2 with twinEv := true, c := .dwait }
  let s4 : S := { s3 with discEv := true }
  let s5 : S := { s4 with appEv := false, stale := false, twinEv := false, discEv := false,
                          pendFlag := true, discRead := true }
  let s6 : S := { s5 with comp := false, removed := false, discRead := false, live := 1,
                          staleRead := true }
  have r : Reachable .readerskip s6 :=
    .step (.step (.step (.step (.step (.step .init
      (Step.moveOut init rfl rfl rfl rfl rfl)) (Step.commit s1 rfl))
      (Step.dropEv s2 rfl (Or.inr rfl))) (Step.discBegin s3 rfl rfl))
      (Step.readSkip s4 rfl rfl)) (Step.restore s5 rfl rfl)
  exact ⟨s6, r, rfl⟩

end SmashTwinDrop

#print axioms SmashTwinDrop.unreg_safe
#print axioms SmashTwinDrop.event_stall
#print axioms SmashTwinDrop.scratch_theft
#print axioms SmashTwinDrop.async_lost
#print axioms SmashTwinDrop.readerskip_stale

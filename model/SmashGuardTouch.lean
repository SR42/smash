/-
  SmashGuardTouch.lean — companion to SmashGuardTouch.tla.

  How the syscall guard touches one pinned page whose settle may have
  failed (VMA cap), racing any number of allocator, owner, decommit and
  compressor steps on that page, in any interleaving.

  The guard: pin (settle: a COMPRESSED or PROT_READ page is made plain RW,
  or the settle fails and leaves it), check (`settled` = ACTIVE or EMPTY),
  then
  * checkwrite (#189): write-touch an unsettled page;
  * readfirst (#190): read-touch it (an inaccessible page faults and is
    restored, an EMPTY one is declined, a decommitted one reads the zero
    page), check again, write-touch a page still unsettled;
  * resettle (the fix): read-touch, check again, and for a page still
    unsettled decide and settle under the page lock (an EMPTY page is left
    alone; nothing is written); a settle that fails again is retried.

  The environment, at any time: allocate a free page, write an owned page
  (faulting it back if it is not writable), free an owned page (it keeps its
  protection), decommit a free page (VmRegion: PROT_RW and MADV_DONTNEED; a
  slab span: MADV_DONTNEED only), and while the guard holds no pin, compress
  an ACTIVE page or (when `mon`) arm it PROT_READ (MONITOR).

  `resettle_safe`: with resettle, PROT_READ pages and settle failures, no
  reachable state has a private frame on a page the allocator believes it
  released.
  `readfirst_safe`: readfirst without PROT_READ pages, the same (#190).
  `readfirst_monitor_hidden_frame`: readfirst with PROT_READ pages reaches
  one (a settle failed on a PROT_READ page; it is freed and decommitted
  between the second check and the write).
  `checkwrite_hidden_frame`: #189's order reaches one without PROT_READ pages.
-/
namespace SmashGuardTouch

set_option maxRecDepth 200000

inductive St | empty | active | compressed | monitor
  deriving DecidableEq

inductive Ph
  | idle
  | pinned
  | checked (d : Bool)   -- d: the check said "touch"
  | readDone (d : Bool)
  | checked2 (d : Bool)  -- the write stage
  | resettle (d : Bool)  -- the locked settle stage
  | done
  deriving DecidableEq

inductive Mode | checkwrite | readfirst | resettle
  deriving DecidableEq

structure S where
  st : St
  racc : Bool   -- a read does not fault (mapped readable: a frame or the zero page)
  wacc : Bool   -- a write does not fault (mapped writable)
  frame : Bool  -- a private frame: RSS
  rel : Bool    -- decommitted, not handed out since
  owned : Bool  -- an object lives on it
  ph : Ph
  deriving DecidableEq

def restore (s : S) : S := { s with st := .active, racc := true, wacc := true, frame := true }

def unsettled (s : S) : Bool := s.st == .compressed || s.st == .monitor

def quiet (s : S) : Bool := s.ph == .idle || s.ph == .done  -- the guard holds no pin

/-- The successors of s, one per transition enabled in s. -/
def next (m : Mode) (mon : Bool) (s : S) : List S :=
  -- the guard
  (match s.ph with
   | .idle =>
     [{ s with ph := .pinned }] ++                                  -- nothing to settle, or the settle failed
     (if unsettled s then [{ restore s with ph := .pinned }] else [])  -- settled
   | .pinned =>
     [{ s with ph := if m == .checkwrite then .checked2 (unsettled s) else .checked (unsettled s) }]
   | .checked d =>                                                   -- the read-touch
     [{ (if d && !s.racc && s.st != .empty then restore s else s) with ph := .readDone d }]
   | .readDone d =>                                                  -- check again
     [{ s with ph := if m == .resettle then .resettle (d && unsettled s) else .checked2 (d && unsettled s) }]
   | .checked2 d =>                                                  -- the write-touch
     if !d then [{ s with ph := .done }]
     else if s.wacc then [{ s with frame := true, ph := .done }]     -- a private frame (CoW)
     else if s.st != .empty then [{ restore s with ph := .done }]     -- faulted: made writable
     else [{ s with ph := .done }]                                    -- declined
   | .resettle d =>                                                  -- one step under the page lock
     if d && unsettled s then [{ restore s with ph := .done }, s]    -- settled, or failed again: retry
     else [{ s with ph := .done }]                                    -- EMPTY (freed) or ACTIVE: nothing
   | .done => []) ++
  -- the environment
  (if !s.owned && s.st == .empty then [{ s with st := .active, owned := true, rel := false }] else []) ++
  (if s.owned then [if s.wacc then { s with frame := true } else restore s] else []) ++
  (if s.owned then [{ s with st := .empty, owned := false }] else []) ++
  (if !s.owned && s.st == .empty && !s.rel
   then [{ s with racc := true, wacc := true, frame := false, rel := true },  -- VmRegion
         { s with frame := false, rel := true }]                          -- a slab span
   else []) ++
  (if s.st == .active && s.wacc && quiet s
   then [{ s with st := .compressed, racc := false, wacc := false, frame := false }] else []) ++
  (if mon && s.st == .active && s.wacc && quiet s
   then [{ s with st := .monitor, racc := true, wacc := false }] else [])

abbrev Step (m : Mode) (mon : Bool) (s t : S) : Prop := t ∈ next m mon s

def hidden (s : S) : Bool := s.st == .empty && s.rel && s.frame
abbrev Hidden (s : S) : Prop := hidden s = true

/-- The allocator's view is consistent and nothing is hidden. -/
def base (s : S) : Bool :=
  (!s.owned || (s.st != .empty && !s.rel)) &&
  (s.owned || s.st == .empty) &&
  (s.st != .compressed || (!s.racc && !s.wacc)) &&
  (s.st != .monitor || !s.wacc) &&
  !hidden s

def Init (mon : Bool) (s : S) : Prop :=
  base s = true ∧ s.ph = .idle ∧ (mon = true ∨ s.st ≠ .monitor)

inductive Reach (m : Mode) (mon : Bool) : S → Prop
  | init (s : S) : Init mon s → Reach m mon s
  | step (s t : S) : Reach m mon s → Step m mon s t → Reach m mon t

/-- Invariant (resettle): base, and the write stage is never reached. -/
def invR (s : S) : Bool :=
  base s && (match s.ph with | .checked2 _ => false | _ => true)

/-- Invariant (readfirst, no PROT_READ pages): base, no MONITOR page, and a
    page checked "no touch" or read-touched is not COMPRESSED (it is pinned),
    so the second check never says "touch". -/
def invF (s : S) : Bool :=
  base s && s.st != .monitor &&
  (s.ph != .checked false || s.st != .compressed) &&
  (match s.ph with | .readDone _ => s.st != .compressed | _ => true) &&
  (s.ph != .checked2 true)

/-- `List.all` at a member, without `List.all_eq_true` (which brings in Quot.sound). -/
theorem all_mem {α : Type} (f : α → Bool) : (l : List α) → (x : α) → l.all f = true → x ∈ l → f x = true
  | [], _, _, hm => nomatch hm
  | y :: l, x, h, hm => by
    have h' : (f y && l.all f) = true := h
    cases hy : f y with
    | false => rw [hy, Bool.false_and] at h'; exact Bool.noConfusion h'
    | true =>
      rw [hy, Bool.true_and] at h'
      cases hm with
      | head => exact hy
      | tail _ hm' => exact all_mem f l x h' hm'

-- The closure proofs split every state on its fields (4 * 2^5 * 11 phases,
-- 1408 states counting the phase flags) and decide each case.

/-- invR is preserved by every resettle transition (PROT_READ arms on). -/
theorem invR_closed (s : S) : (!invR s || (next .resettle true s).all invR) = true := by
  obtain ⟨st, racc, wacc, frame, rel, owned, ph⟩ := s
  cases st <;> cases racc <;> cases wacc <;> cases frame <;> cases rel <;> cases owned <;>
    cases ph <;> (try rename_i d; cases d) <;> decide

/-- invF is preserved by every readfirst transition (no PROT_READ arms). -/
theorem invF_closed (s : S) : (!invF s || (next .readfirst false s).all invF) = true := by
  obtain ⟨st, racc, wacc, frame, rel, owned, ph⟩ := s
  cases st <;> cases racc <;> cases wacc <;> cases frame <;> cases rel <;> cases owned <;>
    cases ph <;> (try rename_i d; cases d) <;> decide

theorem not_hidden_of_base (s : S) : (!base s || !hidden s) = true := by
  obtain ⟨st, racc, wacc, frame, rel, owned, ph⟩ := s
  cases st <;> cases racc <;> cases wacc <;> cases frame <;> cases rel <;> cases owned <;>
    cases ph <;> (try rename_i d; cases d) <;> decide

theorem base_not_hidden (s : S) (h : base s = true) : ¬ Hidden s := by
  intro hh
  have := not_hidden_of_base s
  rw [h, hh] at this
  exact Bool.noConfusion this

theorem closed_step {inv : S → Bool} {m : Mode} {mon : Bool}
    (hc : ∀ s, (!inv s || (next m mon s).all inv) = true)
    (s t : S) (hi : inv s = true) (hs : Step m mon s t) : inv t = true := by
  have h := hc s
  rw [hi, Bool.not_true, Bool.false_or] at h
  exact all_mem _ _ t h hs

theorem invR_init (s : S) (h : Init true s) : invR s = true := by
  obtain ⟨hb, hp, _⟩ := h
  obtain ⟨st, racc, wacc, frame, rel, owned, ph⟩ := s
  cases hp
  simp only [invR, hb, Bool.true_and]

theorem invF_init (s : S) (h : Init false s) : invF s = true := by
  obtain ⟨hb, hp, hm⟩ := h
  obtain ⟨st, racc, wacc, frame, rel, owned, ph⟩ := s
  cases hp
  have hm' : st ≠ .monitor := by
    rcases hm with h | h
    · exact Bool.noConfusion h
    · exact h
  simp only [invF, hb, Bool.true_and]
  cases st
  · decide
  · decide
  · decide
  · exact absurd rfl hm'

theorem base_of_invR (s : S) (h : invR s = true) : base s = true := by
  simp only [invR, Bool.and_eq_true] at h
  exact h.1

theorem base_of_invF (s : S) (h : invF s = true) : base s = true := by
  simp only [invF, Bool.and_eq_true] at h
  exact h.1.1.1.1

/-- The fix: with PROT_READ pages and settle failures, never a private
    frame on a page the allocator believes released. -/
theorem resettle_safe (s : S) (h : Reach .resettle true s) : ¬ Hidden s := by
  have : invR s = true := by
    induction h with
    | init s hi => exact invR_init s hi
    | step s t _ hs ih => exact closed_step invR_closed s t ih hs
  exact base_not_hidden s (base_of_invR s this)

/-- #190 without PROT_READ pages: the same. -/
theorem readfirst_safe (s : S) (h : Reach .readfirst false s) : ¬ Hidden s := by
  have : invF s = true := by
    induction h with
    | init s hi => exact invF_init s hi
    | step s t _ hs ih => exact closed_step invF_closed s t ih hs
  exact base_not_hidden s (base_of_invF s this)

/-- #190 with PROT_READ pages: a settle fails on an owned PROT_READ page; read
    (no fault), check (still unsettled), free, decommit (VmRegion), write. -/
theorem readfirst_monitor_hidden_frame : ∃ s, Reach .readfirst true s ∧ Hidden s := by
  let s0 : S := { st := .monitor, racc := true, wacc := false, frame := true, rel := false,
                  owned := true, ph := .idle }
  have h0 : Reach .readfirst true s0 := Reach.init s0 ⟨by decide, rfl, Or.inl rfl⟩
  let s1 : S := { s0 with ph := .pinned }
  have h1 := Reach.step _ s1 h0 (by decide)
  let s2 : S := { s1 with ph := .checked true }
  have h2 := Reach.step _ s2 h1 (by decide)
  let s3 : S := { s2 with ph := .readDone true }
  have h3 := Reach.step _ s3 h2 (by decide)
  let s4 : S := { s3 with ph := .checked2 true }
  have h4 := Reach.step _ s4 h3 (by decide)
  let s5 : S := { s4 with st := .empty, owned := false }
  have h5 := Reach.step _ s5 h4 (by decide)
  let s6 : S := { s5 with racc := true, wacc := true, frame := false, rel := true }
  have h6 := Reach.step _ s6 h5 (by decide)
  let s7 : S := { s6 with frame := true, ph := .done }
  have h7 := Reach.step _ s7 h6 (by decide)
  exact ⟨s7, h7, by decide⟩

/-- #189: pin (settle fails), check, free, decommit, write: a hidden frame. -/
theorem checkwrite_hidden_frame : ∃ s, Reach .checkwrite false s ∧ Hidden s := by
  let s0 : S := { st := .compressed, racc := false, wacc := false, frame := false, rel := false,
                  owned := true, ph := .idle }
  have h0 : Reach .checkwrite false s0 := Reach.init s0 ⟨by decide, rfl, Or.inr (by decide)⟩
  let s1 : S := { s0 with ph := .pinned }
  have h1 := Reach.step _ s1 h0 (by decide)
  let s2 : S := { s1 with ph := .checked2 true }
  have h2 := Reach.step _ s2 h1 (by decide)
  let s3 : S := { s2 with st := .empty, owned := false }
  have h3 := Reach.step _ s3 h2 (by decide)
  let s4 : S := { s3 with racc := true, wacc := true, frame := false, rel := true }
  have h4 := Reach.step _ s4 h3 (by decide)
  let s5 : S := { s4 with frame := true, ph := .done }
  have h5 := Reach.step _ s5 h4 (by decide)
  exact ⟨s5, h5, by decide⟩

end SmashGuardTouch

#print axioms SmashGuardTouch.resettle_safe
#print axioms SmashGuardTouch.readfirst_safe
#print axioms SmashGuardTouch.readfirst_monitor_hidden_frame
#print axioms SmashGuardTouch.checkwrite_hidden_frame

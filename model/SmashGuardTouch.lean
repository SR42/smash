/-
  SmashGuardTouch.lean — companion to SmashGuardTouch.tla.

  How the syscall guard touches one pinned page whose settle may have
  failed (VMA cap), racing any number of allocator, owner, decommit and
  compressor steps on that page, in any interleaving.

  The guard: pin (settle: a COMPRESSED page is restored, or the settle
  fails and leaves it), check (`settled` = ACTIVE or EMPTY, #189), then
  * checkwrite (#189): write-touch an unsettled page;
  * readfirst (the fix): read-touch it (an inaccessible page faults and is
    restored, an EMPTY one is declined, a decommitted one reads the zero
    page), check again, write-touch only a page still unsettled.

  The environment, at any time: allocate a free page, write an owned page
  (faulting it back if inaccessible), free an owned page (it stays as it
  is), decommit a free page (MADV_DONTNEED: no frame, the allocator believes
  it released), and, while the guard holds no pin, compress an ACTIVE page.

  `reachable_safe`: with readfirst, no reachable state has a private frame
  on a page the allocator believes it released.
  `checkwrite_hidden_frame`: with checkwrite, pin (settle fails) / check /
  free / decommit / write reaches one.
  This model has no PROT_READ state; with one (the .tla's Monitor) a hidden
  frame is still possible after a settle that failed on a PROT_READ page
  (SmashGuardTouch_readfirst_monitor_residual_buggy.cfg).
-/
namespace SmashGuardTouch

set_option maxRecDepth 200000

inductive St | empty | active | compressed
  deriving DecidableEq

inductive Ph
  | idle
  | pinned
  | checked (d : Bool)   -- d: the check said "touch"
  | readDone (d : Bool)
  | checked2 (d : Bool)  -- the write stage
  | done
  deriving DecidableEq

structure S where
  st : St
  acc : Bool    -- mapped RW (a frame or the zero page): an access does not fault
  frame : Bool  -- a private frame: RSS
  rel : Bool    -- decommitted, not handed out since
  owned : Bool  -- an object lives on it
  ph : Ph
  deriving DecidableEq

def restore (s : S) : S := { s with st := .active, acc := true, frame := true }

def unsettled (s : S) : Bool := s.st == .compressed

/-- The successors of s, one per transition enabled in s. `rf`: readfirst
    (true) or checkwrite (false). -/
def next (rf : Bool) (s : S) : List S :=
  -- the guard
  (match s.ph with
   | .idle =>
     [{ s with ph := .pinned }] ++                                  -- nothing to settle, or the settle failed
     (if s.st == .compressed then [{ restore s with ph := .pinned }] else [])  -- settled
   | .pinned =>
     [{ s with ph := if rf then .checked (unsettled s) else .checked2 (unsettled s) }]
   | .checked d =>                                                   -- the read-touch
     [{ (if d && !s.acc && s.st != .empty then restore s else s) with ph := .readDone d }]
   | .readDone d => [{ s with ph := .checked2 (d && unsettled s) }]  -- check again
   | .checked2 d =>                                                  -- the write-touch
     if !d then [{ s with ph := .done }]
     else if s.acc then [{ s with frame := true, ph := .done }]      -- CoW: a private frame
     else if s.st != .empty then [{ restore s with ph := .done }]     -- faulted: restored
     else [{ s with ph := .done }]                                    -- declined
   | .done => []) ++
  -- the environment
  (if !s.owned && s.st == .empty then [{ s with st := .active, owned := true, rel := false }] else []) ++
  (if s.owned then [if s.acc then { s with frame := true } else restore s] else []) ++
  (if s.owned then [{ s with st := .empty, owned := false }] else []) ++
  (if !s.owned && s.st == .empty && !s.rel then [{ s with acc := true, frame := false, rel := true }] else []) ++
  (if s.st == .active && s.acc && (s.ph == .idle || s.ph == .done)
   then [{ s with st := .compressed, acc := false, frame := false }] else [])

abbrev Step (rf : Bool) (s t : S) : Prop := t ∈ next rf s

def hidden (s : S) : Bool := s.st == .empty && s.rel && s.frame
abbrev Hidden (s : S) : Prop := hidden s = true

/-- The allocator's view is consistent and nothing is hidden. -/
def base (s : S) : Bool :=
  (!s.owned || (s.st != .empty && !s.rel)) &&
  (s.owned || s.st == .empty) &&
  (s.st != .compressed || !s.acc) &&
  !hidden s

def Init (s : S) : Prop := base s = true ∧ s.ph = .idle

inductive Reach (rf : Bool) : S → Prop
  | init (s : S) : Init s → Reach rf s
  | step (s t : S) : Reach rf s → Step rf s t → Reach rf t

/-- The inductive invariant (readfirst): base, plus the guard's phases. -/
def inv (s : S) : Bool :=
  base s &&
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

def bools : List Bool := [false, true]
def phs : List Ph :=
  [.idle, .pinned, .checked false, .checked true, .readDone false, .readDone true,
   .checked2 false, .checked2 true, .done]
def sts : List St := [.empty, .active, .compressed]

def allStates : List S :=
  sts.flatMap fun st => bools.flatMap fun acc => bools.flatMap fun frame =>
  bools.flatMap fun rel => bools.flatMap fun owned => phs.map fun ph =>
  { st, acc, frame, rel, owned, ph }

theorem mem_all (s : S) : s ∈ allStates := by
  obtain ⟨st, acc, frame, rel, owned, ph⟩ := s
  cases st <;> cases acc <;> cases frame <;> cases rel <;> cases owned <;>
    cases ph <;> (try rename_i d; cases d) <;> decide

/-- Checked over all 432 states: inv is preserved by every transition. -/
theorem inv_closed :
    (allStates.all fun s => !inv s || (next true s).all inv) = true := by decide

theorem step_inv (s t : S) (hi : inv s = true) (hs : Step true s t) : inv t = true := by
  have h := all_mem _ _ s inv_closed (mem_all s)
  rw [hi, Bool.not_true, Bool.false_or] at h
  exact all_mem _ _ t h hs

theorem init_inv (s : S) (h : Init s) : inv s = true := by
  obtain ⟨hb, hp⟩ := h
  obtain ⟨st, acc, frame, rel, owned, ph⟩ := s
  cases hp
  simp only [inv, hb, Bool.true_and]
  cases st <;> decide

theorem reach_inv (s : S) (h : Reach true s) : inv s = true := by
  induction h with
  | init s hi => exact init_inv s hi
  | step s t _ hs ih => exact step_inv s t ih hs

theorem inv_not_hidden (s : S) (h : inv s = true) : ¬ Hidden s := by
  have := mem_all s
  intro hh
  have hc : (allStates.all fun s => !inv s || !hidden s) = true := by decide
  have := all_mem _ _ s hc this
  rw [h, hh] at this
  exact Bool.noConfusion this

/-- readfirst: never a private frame on a page the allocator believes released. -/
theorem reachable_safe (s : S) (h : Reach true s) : ¬ Hidden s :=
  inv_not_hidden s (reach_inv s h)

/-- checkwrite: pin (settle fails), check, free, decommit, write: a hidden frame. -/
theorem checkwrite_hidden_frame : ∃ s, Reach false s ∧ Hidden s := by
  let s0 : S := { st := .compressed, acc := false, frame := false, rel := false, owned := true, ph := .idle }
  have h0 : Reach false s0 := Reach.init s0 ⟨by decide, rfl⟩
  have h1 := Reach.step _ _ h0 (show Step false s0 { s0 with ph := .pinned } by decide)
  let s1 : S := { s0 with ph := .pinned }
  let s2 : S := { s1 with ph := .checked2 true }
  have h2 := Reach.step _ _ h1 (show Step false s1 s2 by decide)
  let s3 : S := { s2 with st := .empty, owned := false }
  have h3 := Reach.step _ _ h2 (show Step false s2 s3 by decide)
  let s4 : S := { s3 with acc := true, frame := false, rel := true }
  have h4 := Reach.step _ _ h3 (show Step false s3 s4 by decide)
  let s5 : S := { s4 with frame := true, ph := .done }
  have h5 := Reach.step _ _ h4 (show Step false s4 s5 by decide)
  exact ⟨s5, h5, by decide⟩

end SmashGuardTouch

#print axioms SmashGuardTouch.reachable_safe
#print axioms SmashGuardTouch.checkwrite_hidden_frame

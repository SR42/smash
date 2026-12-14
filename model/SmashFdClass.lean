/-
  SmashFdClass.lean — companion to SmashFdClass.tla.

  Which of write()'s variants the syscall guard applies to an fd, while the
  app rebinds the fd number through smash's wrappers (seen) or through calls
  smash does not interpose (glibc's internal close / open: unseen).
  A device variant must apply when the fd is the device (else the guard
  under-pins: EFAULT), and should not when it is a plain file (else the
  guard pins the range a pointer-shaped word in the data names).

  `percall_safe`: classifying the fd (fstat) at every call never under-pins
  and never applies the device variant to a file, in every reachable state,
  when the program does not rebind the number during its own call.
  `merged_garbage`: master (every variant on every fd) applies the device
  variant to a file.
  `cache_underpin`: a per-fd cache invalidated only by seen close / open
  under-pins after an unseen rebinding (fclose + fopen of a device).
  `percall_race_underpin`: another thread rebinding the number between the
  guard's fstat and the kernel's fd lookup is the one way left to under-pin
  (the program then races its own write).
-/
namespace SmashFdClass

set_option maxRecDepth 100000

inductive Obj | file | dev | none
  deriving DecidableEq
inductive Cache | file | dev | unknown
  deriving DecidableEq
inductive Pc | idle | decide | kernel
  deriving DecidableEq
inductive Mode | merged | cache | percall
  deriving DecidableEq

structure S where
  bound : Obj
  cache : Cache
  pc : Pc
  applyDev : Bool
  under : Bool
  garbage : Bool
  deriving DecidableEq

def objs : List Obj := [.file, .dev, .none]
def toCache : Obj → Cache
  | .file => .file
  | .dev => .dev
  | .none => .unknown

def canRebind (race : Bool) (s : S) : Bool := s.pc == .idle || (race && s.pc == .kernel)

def next (m : Mode) (race : Bool) (s : S) : List S :=
  (if canRebind race s then objs.map fun o => { s with bound := o, cache := .unknown } else []) ++  -- seen
  (if canRebind race s then objs.map fun o => { s with bound := o } else []) ++                     -- unseen
  (if s.pc == .idle && s.bound != .none then [{ s with pc := .decide }] else []) ++
  (if s.pc == .decide then
     [match m with
      | .merged => { s with pc := .kernel, applyDev := true }
      | .cache =>
        if s.cache == .unknown
        then { s with pc := .kernel, applyDev := s.bound == .dev, cache := toCache s.bound }
        else { s with pc := .kernel, applyDev := s.cache == .dev }
      | .percall => { s with pc := .kernel, applyDev := s.bound == .dev }]
   else []) ++
  (if s.pc == .kernel then
     [{ s with pc := .idle, under := s.under || (s.bound == .dev && !s.applyDev),
               garbage := s.garbage || (s.bound == .file && s.applyDev) }]
   else [])

abbrev Step (m : Mode) (race : Bool) (s t : S) : Prop := t ∈ next m race s

def Init (s : S) : Prop := s.cache = .unknown ∧ s.pc = .idle ∧ s.applyDev = false ∧
  s.under = false ∧ s.garbage = false

inductive Reach (m : Mode) (race : Bool) : S → Prop
  | init (s : S) : Init s → Reach m race s
  | step (s t : S) : Reach m race s → Step m race s t → Reach m race t

/-- percall without a race: what decide found is what the kernel uses. -/
def inv (s : S) : Bool :=
  !s.under && !s.garbage && (s.pc != .kernel || s.applyDev == (s.bound == .dev))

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
def allStates : List S :=
  objs.flatMap fun bound => [Cache.file, .dev, .unknown].flatMap fun cache =>
  [Pc.idle, .decide, .kernel].flatMap fun pc => bools.flatMap fun applyDev =>
  bools.flatMap fun under => bools.map fun garbage => { bound, cache, pc, applyDev, under, garbage }

theorem mem_all (s : S) : s ∈ allStates := by
  obtain ⟨b, c, p, a, u, g⟩ := s
  cases b <;> cases c <;> cases p <;> cases a <;> cases u <;> cases g <;> decide

theorem inv_closed :
    (allStates.all fun s => !inv s || (next .percall false s).all inv) = true := by decide

theorem step_inv (s t : S) (hi : inv s = true) (hs : Step .percall false s t) : inv t = true := by
  have h := all_mem _ _ s inv_closed (mem_all s)
  rw [hi, Bool.not_true, Bool.false_or] at h
  exact all_mem _ _ t h hs

theorem init_inv (s : S) (h : Init s) : inv s = true := by
  obtain ⟨b, c, p, a, u, g⟩ := s
  obtain ⟨_, hp, _, hu, hg⟩ := h
  simp only at hp hu hg
  subst hp hu hg
  cases b <;> cases c <;> cases a <;> decide

theorem reach_inv (s : S) (h : Reach .percall false s) : inv s = true := by
  induction h with
  | init s hi => exact init_inv s hi
  | step s t _ hs ih => exact step_inv s t ih hs

/-- The fix: never under-pins a device, never applies the device variant to a file. -/
theorem percall_safe (s : S) (h : Reach .percall false s) : s.under = false ∧ s.garbage = false := by
  have hi := reach_inv s h
  obtain ⟨b, c, p, a, u, g⟩ := s
  revert hi
  cases b <;> cases c <;> cases p <;> cases a <;> cases u <;> cases g <;> decide

def s0 (b : Obj) : S := { bound := b, cache := .unknown, pc := .idle, applyDev := false, under := false, garbage := false }

theorem init0 (b : Obj) : Init (s0 b) := ⟨rfl, rfl, rfl, rfl, rfl⟩

/-- master: the device variant on a plain file. -/
theorem merged_garbage : ∃ s, Reach .merged false s ∧ s.garbage = true := by
  have h0 := Reach.init (m := .merged) (race := false) _ (init0 .file)
  have h1 := Reach.step _ { s0 .file with pc := .decide } h0 (by decide)
  have h2 := Reach.step _ { s0 .file with pc := .kernel, applyDev := true } h1 (by decide)
  have h3 := Reach.step _ { s0 .file with pc := .idle, applyDev := true, garbage := true } h2 (by decide)
  exact ⟨_, h3, rfl⟩

/-- A per-fd cache: write to a file (cached), unseen close + open of a device, write. -/
theorem cache_underpin : ∃ s, Reach .cache false s ∧ s.under = true := by
  have h0 := Reach.init (m := .cache) (race := false) _ (init0 .file)
  have h1 := Reach.step _ { s0 .file with pc := .decide } h0 (by decide)
  have h2 := Reach.step _ { s0 .file with pc := .kernel, cache := .file } h1 (by decide)
  have h3 := Reach.step _ { s0 .file with cache := .file } h2 (by decide)
  have h4 := Reach.step _ { s0 .dev with cache := .file } h3 (by decide)
  have h5 := Reach.step _ { s0 .dev with cache := .file, pc := .decide } h4 (by decide)
  have h6 := Reach.step _ { s0 .dev with cache := .file, pc := .kernel } h5 (by decide)
  have h7 := Reach.step _ { s0 .dev with cache := .file, under := true } h6 (by decide)
  exact ⟨_, h7, rfl⟩

/-- percall, another thread rebinding the number between fstat and the kernel. -/
theorem percall_race_underpin : ∃ s, Reach .percall true s ∧ s.under = true := by
  have h0 := Reach.init (m := .percall) (race := true) _ (init0 .file)
  have h1 := Reach.step _ { s0 .file with pc := .decide } h0 (by decide)
  have h2 := Reach.step _ { s0 .file with pc := .kernel } h1 (by decide)
  have h3 := Reach.step _ { s0 .dev with pc := .kernel } h2 (by decide)
  have h4 := Reach.step _ { s0 .dev with under := true } h3 (by decide)
  exact ⟨_, h4, rfl⟩

end SmashFdClass

#print axioms SmashFdClass.percall_safe
#print axioms SmashFdClass.merged_garbage
#print axioms SmashFdClass.cache_underpin
#print axioms SmashFdClass.percall_race_underpin

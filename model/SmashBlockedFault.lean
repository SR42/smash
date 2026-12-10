/-
  SmashBlockedFault.lean — companion to SmashBlockedFault.tla.

  glibc frees cached thread stacks with every signal blocked and reads each
  one's DTV (an ld.so allocation). A fault there cannot be handled: the
  process dies. Here any number of threads (an arbitrary type `T`), each
  live, cached or freed; an exiting thread blocks signals and frees any set
  of cached stacks (and its own), reading their DTVs.

  * `Mode.system` (the fix: ld.so's allocations are system memory, never
    reclaimed): `reachable_safe`, the process is never killed.
  * `Mode.smash` (before the fix) and `Mode.warm` (touch only the exiting
    thread's own DTV first): `smash_dies`, `warm_dies` are reachable deaths
    (two threads).
-/
namespace SmashBlockedFault

inductive Mode where | smash | warm | system
  deriving DecidableEq, Repr
inductive St where | live | cached | exiting | freed
  deriving DecidableEq, Repr
inductive Prot where | rw | gone
  deriving DecidableEq, Repr

structure S (T : Type) where
  st : T → St
  prot : T → Prot
  dead : Bool

variable {T : Type} [DecidableEq T]

def init : S T := ⟨fun _ => .live, fun _ => .rw, false⟩

def upd {α : Type} (f : T → α) (t : T) (v : α) : T → α := fun u => if u = t then v else f u

inductive Step (m : Mode) : S T → S T → Prop where
  /-- a thread exits under the cache limit: its stack is cached -/
  | cache (s : S T) (t : T) : s.st t = .live → Step m s { s with st := upd s.st t .cached }
  /-- the compressor reclaims a DTV page in smash memory -/
  | reclaim (s : S T) (t : T) : m ≠ .system → s.st t ≠ .freed → s.prot t = .rw →
      Step m s { s with prot := upd s.prot t .gone }
  /-- a live thread's own TLS access: a handled user-mode fault -/
  | touch (s : S T) (t : T) : s.st t = .live → s.prot t = .gone →
      Step m s { s with prot := upd s.prot t .rw }
  /-- a thread starts exiting (warm: touches its own DTV), then blocks signals -/
  | block (s : S T) (t : T) : s.st t = .live →
      Step m s { s with st := upd s.st t .exiting,
                        prot := if m = .warm then upd s.prot t .rw else s.prot }
  /-- signals blocked: glibc frees the stack of `v` (a cached one, or its own),
      reading v's DTV -/
  | free (s : S T) (t v : T) : s.st t = .exiting → (s.st v = .cached ∨ v = t) →
      Step m s { s with st := upd s.st v .freed, dead := s.dead || decide (s.prot v ≠ .rw) }

inductive Reachable (m : Mode) : S T → Prop where
  | init : Reachable m init
  | step {s t : S T} : Reachable m s → Step m s t → Reachable m t

/-- The fix: every DTV stays accessible and the process is never killed. -/
theorem reachable_safe {s : S T} (h : Reachable .system s) : (∀ t, s.prot t = .rw) ∧ s.dead = false := by
  induction h with
  | init => exact ⟨fun _ => rfl, rfl⟩
  | step _ hs ih =>
    obtain ⟨hp, hd⟩ := ih
    cases hs with
    | cache _ _ => exact ⟨hp, hd⟩
    | reclaim _ hm _ _ => exact absurd rfl hm
    | touch t _ _ =>
        refine ⟨fun u => ?_, hd⟩
        show upd _ t Prot.rw u = Prot.rw
        unfold upd
        split
        · rfl
        · exact hp u
    | block t _ =>
        refine ⟨fun u => ?_, hd⟩
        dsimp only
        split
        · next h => cases h
        · exact hp u
    | free _ v _ _ =>
        refine ⟨hp, ?_⟩
        dsimp only
        rw [hd, hp v]; decide

/-- Before the fix (two threads): one thread's stack is cached, its DTV is
    reclaimed, the other exits and frees it with signals blocked: killed. -/
theorem smash_dies : ∃ s : S Bool, Reachable .smash s ∧ s.dead = true := by
  let s1 : S Bool := { (init : S Bool) with st := upd (init : S Bool).st false .cached }
  let s2 : S Bool := { s1 with prot := upd s1.prot false .gone }
  let s3 : S Bool := { s2 with st := upd s2.st true .exiting, prot := s2.prot }
  let s4 : S Bool := { s3 with st := upd s3.st false .freed, dead := true }
  have r1 : Reachable .smash s1 := .step .init (Step.cache _ false rfl)
  have r2 : Reachable .smash s2 := .step r1 (Step.reclaim s1 false (by decide) (by decide) rfl)
  have r3 : Reachable .smash s3 := .step r2 (Step.block s2 true rfl)
  have r4 : Reachable .smash s4 := .step r3 (Step.free s3 true false rfl (Or.inl rfl))
  exact ⟨s4, r4, rfl⟩

/-- Touching only the exiting thread's own DTV leaves the cached one cold. -/
theorem warm_dies : ∃ s : S Bool, Reachable .warm s ∧ s.dead = true := by
  let s1 : S Bool := { (init : S Bool) with st := upd (init : S Bool).st false .cached }
  let s2 : S Bool := { s1 with prot := upd s1.prot false .gone }
  let s3 : S Bool := { s2 with st := upd s2.st true .exiting, prot := upd s2.prot true .rw }
  let s4 : S Bool := { s3 with st := upd s3.st false .freed, dead := true }
  have r1 : Reachable .warm s1 := .step .init (Step.cache _ false rfl)
  have r2 : Reachable .warm s2 := .step r1 (Step.reclaim s1 false (by decide) (by decide) rfl)
  have r3 : Reachable .warm s3 := .step r2 (Step.block s2 true rfl)
  have r4 : Reachable .warm s4 := .step r3 (Step.free s3 true false rfl (Or.inl rfl))
  exact ⟨s4, r4, rfl⟩

end SmashBlockedFault

#print axioms SmashBlockedFault.reachable_safe
#print axioms SmashBlockedFault.smash_dies
#print axioms SmashBlockedFault.warm_dies

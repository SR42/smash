/-
  Lean 4 formalization of smash's stack-base query against glibc's
  pthread_getattr_np (companion to model/SmashStackBaseQuery.tla; code in
  smash_heap.h computeThreadStackBase and SmashHeap::threadInit).

  glibc's pthread_getattr_np(u) holds u's descriptor lock (not recursive)
  while it realloc()s the affinity mask. smash resolved a thread's stack
  base lazily, on the thread's first allocation, by calling
  pthread_getattr_np(self): when that first allocation IS glibc's realloc,
  the nested query waits for a lock the thread (or a peer doing the same)
  holds. The fix resolves the base in threadInit, before app code runs and
  holding no lock; smash's reentrancy guard covers the realloc inside it.

  Each thread: [prime: guard on, lock own, realloc (guarded), unlock, base
  cached] then the app's pthread_getattr_np(u) for some thread u: lock u,
  realloc (smash queries iff no cached base and no guard: lock own, unlock),
  unlock u.

  Results, for ANY thread type with decidable equality:
    • `reachable_inv` — with priming, the nested query is unreachable and
      every lock is held exactly by a thread at a holding step (inductive
      invariant `Inv`).
    • `progress` — with priming, every reachable state in which some thread
      is not done has an enabled step: no deadlock (a waiter's lock is held
      by a thread at a non-blocking step, since nobody waits while holding).
    • `lazy_deadlock` — without priming, one thread whose first allocation is
      glibc's realloc reaches a state with no enabled step.
-/

namespace SmashStackBaseQuery

inductive Pc where
  | start | pAcq | pRealloc | pRel | app | aAcq | aRealloc | sAcq | sRel | aRel | done
  deriving DecidableEq, Repr

open Pc

structure St (T : Type) where
  pc        : T → Pc
  owner     : T → Option T   -- holder of thread l's descriptor lock
  base      : T → Bool       -- stack base cached
  computing : T → Bool       -- smash's reentrancy guard
  target    : T → Option T   -- the app's pthread_getattr_np argument

variable {T : Type} [DecidableEq T]

def upd {α : Type} (f : T → α) (t : T) (v : α) : T → α := fun u => if u = t then v else f u

@[simp] theorem upd_same {α : Type} (f : T → α) (t : T) (v : α) : upd f t v t = v := by
  simp [upd]
theorem upd_other {α : Type} (f : T → α) (t u : T) (v : α) (h : u ≠ t) : upd f t v u = f u := by
  simp [upd, h]

/-- One step of thread t. `prime` selects the fix. -/
inductive Step (prime : Bool) : St T → St T → Prop where
  | start {s : St T} {t : T} : s.pc t = start →
      Step prime s (if prime then { s with pc := upd s.pc t pAcq, computing := upd s.computing t true }
                    else { s with pc := upd s.pc t app })
  | pAcq {s : St T} {t : T} : s.pc t = pAcq → s.owner t = none →
      Step prime s { s with pc := upd s.pc t pRealloc, owner := upd s.owner t (some t) }
  | pRealloc {s : St T} {t : T} : s.pc t = pRealloc →
      Step prime s { s with pc := upd s.pc t pRel }
  | pRel {s : St T} {t : T} : s.pc t = pRel →
      Step prime s { s with pc := upd s.pc t app, owner := upd s.owner t none,
                            base := upd s.base t true, computing := upd s.computing t false }
  | app {s : St T} {t u : T} : s.pc t = app →
      Step prime s { s with pc := upd s.pc t aAcq, target := upd s.target t (some u) }
  | aAcq {s : St T} {t l : T} : s.pc t = aAcq → s.target t = some l → s.owner l = none →
      Step prime s { s with pc := upd s.pc t aRealloc, owner := upd s.owner l (some t) }
  | aReallocQuery {s : St T} {t : T} : s.pc t = aRealloc → s.base t = false → s.computing t = false →
      Step prime s { s with pc := upd s.pc t sAcq, computing := upd s.computing t true }
  | aReallocCached {s : St T} {t : T} : s.pc t = aRealloc → (s.base t = true ∨ s.computing t = true) →
      Step prime s { s with pc := upd s.pc t aRel }
  | sAcq {s : St T} {t : T} : s.pc t = sAcq → s.owner t = none →
      Step prime s { s with pc := upd s.pc t sRel, owner := upd s.owner t (some t) }
  | sRel {s : St T} {t : T} : s.pc t = sRel →
      Step prime s { s with pc := upd s.pc t aRel, owner := upd s.owner t none,
                            base := upd s.base t true, computing := upd s.computing t false }
  | aRel {s : St T} {t l : T} : s.pc t = aRel → s.target t = some l →
      Step prime s { s with pc := upd s.pc t done, owner := upd s.owner l none }

def init : St T :=
  { pc := fun _ => start, owner := fun _ => none, base := fun _ => false,
    computing := fun _ => false, target := fun _ => none }

inductive Reachable (prime : Bool) : St T → Prop where
  | init : Reachable prime init
  | step {s s' : St T} : Reachable prime s → Step prime s s' → Reachable prime s'

-- ── The fixed system: inductive invariant ───────────────────────────────────

/-- Lock l is held by t exactly when t is at a step that holds it. -/
def Holds (s : St T) (t l : T) : Prop :=
  ((s.pc t = pRealloc ∨ s.pc t = pRel) ∧ l = t) ∨
  ((s.pc t = aRealloc ∨ s.pc t = aRel) ∧ s.target t = some l)

def Inv (s : St T) : Prop :=
  (∀ t, s.pc t ≠ sAcq ∧ s.pc t ≠ sRel) ∧
  (∀ t, (s.pc t = pAcq ∨ s.pc t = pRealloc ∨ s.pc t = pRel) → s.computing t = true) ∧
  (∀ t, (s.pc t = app ∨ s.pc t = aAcq ∨ s.pc t = aRealloc ∨ s.pc t = aRel) → s.base t = true) ∧
  (∀ t, (s.pc t = aAcq ∨ s.pc t = aRealloc ∨ s.pc t = aRel) → s.target t ≠ none) ∧
  (∀ l t, s.owner l = some t ↔ Holds s t l)

theorem inv_init : Inv (init : St T) := by
  refine ⟨?_, ?_, ?_, ?_, ?_⟩ <;> intros <;> simp_all [init, Holds]

/-- Holding pcs (at most one lock each) are pairwise exclusive. -/
theorem holds_unique (s : St T) (_hi : Inv s) (t l l' : T) (h : Holds s t l) (h' : Holds s t l') : l = l' := by
  unfold Holds at h h'
  rcases h with ⟨hp, rfl⟩ | ⟨hp, ht⟩ <;> rcases h' with ⟨hp', rfl⟩ | ⟨hp', ht'⟩
  · rfl
  · rcases hp with hp | hp <;> rcases hp' with hp' | hp' <;> rw [hp] at hp' <;> cases hp'
  · rcases hp with hp | hp <;> rcases hp' with hp' | hp' <;> rw [hp] at hp' <;> cases hp'
  · rw [ht] at ht'; cases ht'; rfl

theorem inv_step (s s' : St T) (hi : Inv s) (h : Step true s s') : Inv s' := by
  obtain ⟨hs, hc, hb, htg, ho⟩ := hi
  cases h with
  | @start t hp =>
    simp only [ite_true]
    refine ⟨?_, ?_, ?_, ?_, ?_⟩
    · intro u; by_cases e : u = t
      · subst e; simp
      · simp [upd_other _ _ _ _ e, hs u]
    · intro u hu; by_cases e : u = t
      · subst e; simp
      · simp only [upd_other _ _ _ _ e] at hu ⊢; exact hc u hu
    · intro u hu; by_cases e : u = t
      · subst e; simp at hu
      · simp only [upd_other _ _ _ _ e] at hu ⊢; exact hb u hu
    · intro u hu; by_cases e : u = t
      · subst e; simp at hu
      · simp only [upd_other _ _ _ _ e] at hu ⊢; exact htg u hu
    · intro l u; rw [ho l u]; unfold Holds; by_cases e : u = t
      · subst e; simp [hp]
      · simp only [upd_other _ _ _ _ e]
  | @pAcq t hp hfree =>
    refine ⟨?_, ?_, ?_, ?_, ?_⟩
    · intro u; by_cases e : u = t
      · subst e; simp
      · simp [upd_other _ _ _ _ e, hs u]
    · intro u hu; by_cases e : u = t
      · subst e; exact hc u (Or.inl hp)
      · simp only [upd_other _ _ _ _ e] at hu; exact hc u hu
    · intro u hu; by_cases e : u = t
      · subst e; simp at hu
      · simp only [upd_other _ _ _ _ e] at hu ⊢; exact hb u hu
    · intro u hu; by_cases e : u = t
      · subst e; simp at hu
      · simp only [upd_other _ _ _ _ e] at hu ⊢; exact htg u hu
    · intro l u
      unfold Holds; simp only
      by_cases el : l = t
      · subst el
        simp only [upd_same, Option.some.injEq]
        constructor
        · intro e; subst e; exact Or.inl ⟨Or.inl (upd_same _ _ _), rfl⟩
        · intro hh
          by_cases eu : u = l
          · exact eu.symm
          · rw [upd_other _ _ _ _ eu] at hh
            have : Holds s u l := hh
            rw [← ho] at this; rw [hfree] at this; cases this
      · rw [upd_other _ _ _ _ el, ho l u]; unfold Holds
        by_cases eu : u = t
        · subst eu
          simp only [upd_same]
          constructor
          · intro hh; rcases hh with ⟨hq, _⟩ | ⟨hq, _⟩ <;> rcases hq with hq | hq <;> rw [hp] at hq <;> cases hq
          · intro hh; rcases hh with ⟨_, e⟩ | ⟨hq, _⟩
            · exact absurd e el
            · rcases hq with hq | hq <;> cases hq
        · simp only [upd_other _ _ _ _ eu]
  | @pRealloc t hp =>
    refine ⟨?_, ?_, ?_, ?_, ?_⟩
    · intro u; by_cases e : u = t
      · subst e; simp
      · simp [upd_other _ _ _ _ e, hs u]
    · intro u hu; by_cases e : u = t
      · subst e; exact hc u (Or.inr (Or.inl hp))
      · simp only [upd_other _ _ _ _ e] at hu; exact hc u hu
    · intro u hu; by_cases e : u = t
      · subst e; simp at hu
      · simp only [upd_other _ _ _ _ e] at hu ⊢; exact hb u hu
    · intro u hu; by_cases e : u = t
      · subst e; simp at hu
      · simp only [upd_other _ _ _ _ e] at hu ⊢; exact htg u hu
    · intro l u; rw [ho l u]; unfold Holds; by_cases e : u = t
      · subst e; simp [hp]
      · simp only [upd_other _ _ _ _ e]
  | @pRel t hp =>
    refine ⟨?_, ?_, ?_, ?_, ?_⟩
    · intro u; by_cases e : u = t
      · subst e; simp
      · simp [upd_other _ _ _ _ e, hs u]
    · intro u hu; by_cases e : u = t
      · subst e; simp at hu
      · simp only [upd_other _ _ _ _ e] at hu ⊢; exact hc u hu
    · intro u hu; by_cases e : u = t
      · subst e; simp
      · simp only [upd_other _ _ _ _ e] at hu ⊢; exact hb u hu
    · intro u hu; by_cases e : u = t
      · subst e; simp at hu
      · simp only [upd_other _ _ _ _ e] at hu ⊢; exact htg u hu
    · intro l u
      unfold Holds; simp only
      by_cases el : l = t
      · subst el
        simp only [upd_same]
        constructor
        · intro e; cases e
        · intro hh
          by_cases eu : u = l
          · subst eu; simp at hh
          · rw [upd_other _ _ _ _ eu] at hh
            have h1 : Holds s u l := hh
            have h2 : Holds s l l := Or.inl ⟨Or.inr hp, rfl⟩
            rw [← ho] at h1 h2; rw [h2] at h1; cases h1; exact absurd rfl eu
      · rw [upd_other _ _ _ _ el, ho l u]; unfold Holds
        by_cases eu : u = t
        · subst eu
          simp only [upd_same]
          constructor
          · intro hh; rcases hh with ⟨_, e⟩ | ⟨hq, _⟩
            · exact absurd e el
            · rcases hq with hq | hq <;> rw [hp] at hq <;> cases hq
          · intro hh; rcases hh with ⟨hq, _⟩ | ⟨hq, _⟩ <;> rcases hq with hq | hq <;> cases hq
        · simp only [upd_other _ _ _ _ eu]
  | @app t u hp =>
    refine ⟨?_, ?_, ?_, ?_, ?_⟩
    · intro v; by_cases e : v = t
      · subst e; simp
      · simp [upd_other _ _ _ _ e, hs v]
    · intro v hv; by_cases e : v = t
      · subst e; simp at hv
      · simp only [upd_other _ _ _ _ e] at hv ⊢; exact hc v hv
    · intro v hv; by_cases e : v = t
      · subst e; exact hb v (Or.inl hp)
      · simp only [upd_other _ _ _ _ e] at hv ⊢; exact hb v hv
    · intro v hv; by_cases e : v = t
      · subst e; simp
      · simp only [upd_other _ _ _ _ e] at hv ⊢; exact htg v hv
    · intro l v; rw [ho l v]; unfold Holds; by_cases e : v = t
      · subst e; simp [hp]
      · simp only [upd_other _ _ _ _ e]
  | @aAcq t l hp htl hfree =>
    refine ⟨?_, ?_, ?_, ?_, ?_⟩
    · intro u; by_cases e : u = t
      · subst e; simp
      · simp [upd_other _ _ _ _ e, hs u]
    · intro u hu; by_cases e : u = t
      · subst e; simp at hu
      · simp only [upd_other _ _ _ _ e] at hu ⊢; exact hc u hu
    · intro u hu; by_cases e : u = t
      · subst e; exact hb u (Or.inr (Or.inl hp))
      · simp only [upd_other _ _ _ _ e] at hu ⊢; exact hb u hu
    · intro u hu; by_cases e : u = t
      · subst e; exact htg u (Or.inl hp)
      · simp only [upd_other _ _ _ _ e] at hu ⊢; exact htg u hu
    · intro m u
      unfold Holds; simp only
      by_cases em : m = l
      · subst em
        simp only [upd_same, Option.some.injEq]
        constructor
        · intro e; subst e; exact Or.inr ⟨Or.inl (upd_same _ _ _), htl⟩
        · intro hh
          by_cases eu : u = t
          · exact eu.symm
          · rw [upd_other _ _ _ _ eu] at hh
            have : Holds s u m := hh
            rw [← ho] at this; rw [hfree] at this; cases this
      · rw [upd_other _ _ _ _ em, ho m u]; unfold Holds
        by_cases eu : u = t
        · subst eu
          simp only [upd_same]
          constructor
          · intro hh; rcases hh with ⟨hq, _⟩ | ⟨hq, _⟩ <;> rcases hq with hq | hq <;> rw [hp] at hq <;> cases hq
          · intro hh; rcases hh with ⟨hq, _⟩ | ⟨_, ht⟩
            · rcases hq with hq | hq <;> cases hq
            · rw [htl] at ht; cases ht; exact absurd rfl em
        · simp only [upd_other _ _ _ _ eu]
  | @aReallocQuery t hp hbf _ =>
    have := hb t (Or.inr (Or.inr (Or.inl hp)))
    rw [hbf] at this; cases this
  | @aReallocCached t hp _ =>
    refine ⟨?_, ?_, ?_, ?_, ?_⟩
    · intro u; by_cases e : u = t
      · subst e; simp
      · simp [upd_other _ _ _ _ e, hs u]
    · intro u hu; by_cases e : u = t
      · subst e; simp at hu
      · simp only [upd_other _ _ _ _ e] at hu ⊢; exact hc u hu
    · intro u hu; by_cases e : u = t
      · subst e; exact hb u (Or.inr (Or.inr (Or.inl hp)))
      · simp only [upd_other _ _ _ _ e] at hu ⊢; exact hb u hu
    · intro u hu; by_cases e : u = t
      · subst e; exact htg u (Or.inr (Or.inl hp))
      · simp only [upd_other _ _ _ _ e] at hu ⊢; exact htg u hu
    · intro l u; rw [ho l u]; unfold Holds; by_cases e : u = t
      · subst e; simp [hp]
      · simp only [upd_other _ _ _ _ e]
  | @sAcq t hp _ => exact absurd hp (hs t).1
  | @sRel t hp => exact absurd hp (hs t).2
  | @aRel t l hp htl =>
    refine ⟨?_, ?_, ?_, ?_, ?_⟩
    · intro u; by_cases e : u = t
      · subst e; simp
      · simp [upd_other _ _ _ _ e, hs u]
    · intro u hu; by_cases e : u = t
      · subst e; simp at hu
      · simp only [upd_other _ _ _ _ e] at hu ⊢; exact hc u hu
    · intro u hu; by_cases e : u = t
      · subst e; simp at hu
      · simp only [upd_other _ _ _ _ e] at hu ⊢; exact hb u hu
    · intro u hu; by_cases e : u = t
      · subst e; simp at hu
      · simp only [upd_other _ _ _ _ e] at hu ⊢; exact htg u hu
    · intro m u
      unfold Holds; simp only
      have hheld : Holds s t l := Or.inr ⟨Or.inr hp, htl⟩
      by_cases em : m = l
      · subst em
        simp only [upd_same]
        constructor
        · intro e; cases e
        · intro hh
          by_cases eu : u = t
          · subst eu; simp at hh
          · rw [upd_other _ _ _ _ eu] at hh
            have h1 : Holds s u m := hh
            have h2 := hheld
            rw [← ho] at h1 h2; rw [h2] at h1; cases h1; exact absurd rfl eu
      · rw [upd_other _ _ _ _ em, ho m u]
        by_cases eu : u = t
        · subst eu
          unfold Holds
          simp only [upd_same]
          constructor
          · intro hh
            exact absurd (holds_unique s ⟨hs, hc, hb, htg, ho⟩ u l m hheld hh).symm em
          · intro hh; rcases hh with ⟨hq, _⟩ | ⟨hq, _⟩ <;> rcases hq with hq | hq <;> cases hq
        · unfold Holds; simp only [upd_other _ _ _ _ eu]

theorem reachable_inv (s : St T) (h : Reachable true s) : Inv s := by
  induction h with
  | init => exact inv_init
  | step _ hs ih => exact inv_step _ _ ih hs

/-- A thread at a holding step can always move. -/
theorem holder_steps (s : St T) (hi : Inv s) (t l : T) (h : Holds s t l) : ∃ s', Step true s s' := by
  obtain ⟨-, -, hb, -, -⟩ := hi
  rcases h with ⟨hp | hp, _⟩ | ⟨hp | hp, ht⟩
  · exact ⟨_, Step.pRealloc hp⟩
  · exact ⟨_, Step.pRel hp⟩
  · exact ⟨_, Step.aReallocCached hp (Or.inl (hb t (Or.inr (Or.inr (Or.inl hp)))))⟩
  · exact ⟨_, Step.aRel hp ht⟩

/-- With priming: no reachable deadlock. -/
theorem progress (s : St T) (h : Reachable true s) (t : T) (hnd : s.pc t ≠ done) :
    ∃ s', Step true s s' := by
  have hi := reachable_inv s h
  obtain ⟨hs, hc, hb, htg, ho⟩ := hi
  cases hpc : s.pc t with
  | start => exact ⟨_, Step.start hpc⟩
  | pAcq =>
    cases hown : s.owner t with
    | none => exact ⟨_, Step.pAcq hpc hown⟩
    | some u => exact holder_steps s ⟨hs, hc, hb, htg, ho⟩ u t ((ho t u).1 hown)
  | pRealloc => exact ⟨_, Step.pRealloc hpc⟩
  | pRel => exact ⟨_, Step.pRel hpc⟩
  | app => exact ⟨_, Step.app (u := t) hpc⟩
  | aAcq =>
    cases htl : s.target t with
    | none => exact absurd htl (htg t (Or.inl hpc))
    | some l =>
      cases hown : s.owner l with
      | none => exact ⟨_, Step.aAcq hpc htl hown⟩
      | some u => exact holder_steps s ⟨hs, hc, hb, htg, ho⟩ u l ((ho l u).1 hown)
  | aRealloc => exact ⟨_, Step.aReallocCached hpc (Or.inl (hb t (Or.inr (Or.inr (Or.inl hpc)))))⟩
  | sAcq => exact absurd hpc (hs t).1
  | sRel => exact absurd hpc (hs t).2
  | aRel =>
    cases htl : s.target t with
    | none => exact absurd htl (htg t (Or.inr (Or.inr hpc)))
    | some l => exact ⟨_, Step.aRel hpc htl⟩
  | done => exact absurd hpc hnd

-- ── Without priming: a one-thread deadlock ──────────────────────────────────

/-- start → app(self) → lock own (glibc) → realloc with no cached base and no
    guard, so smash queries → waits for the lock the thread itself holds. -/
theorem lazy_deadlock :
    ∃ s : St Unit, Reachable false s ∧ s.pc () ≠ done ∧ ∀ s', ¬ Step false s s' := by
  have r1 := Reachable.step (Reachable.init (T := Unit) (prime := false))
    (Step.start (t := ()) rfl)
  have r2 := Reachable.step r1 (Step.app (t := ()) (u := ()) rfl)
  have r3 := Reachable.step r2 (Step.aAcq (t := ()) (l := ()) rfl rfl rfl)
  have r4 := Reachable.step r3 (Step.aReallocQuery (t := ()) rfl rfl rfl)
  refine ⟨_, r4, ?_, ?_⟩
  · intro h; exact nomatch h
  · intro s' h
    cases h with
    | start hp => exact nomatch hp
    | pAcq hp _ => exact nomatch hp
    | pRealloc hp => exact nomatch hp
    | pRel hp => exact nomatch hp
    | app hp => exact nomatch hp
    | aAcq hp _ _ => exact nomatch hp
    | aReallocQuery hp _ _ => exact nomatch hp
    | aReallocCached hp _ => exact nomatch hp
    | sAcq _ hown => exact nomatch hown
    | sRel hp => exact nomatch hp
    | aRel hp _ => exact nomatch hp

end SmashStackBaseQuery

#print axioms SmashStackBaseQuery.reachable_inv
#print axioms SmashStackBaseQuery.progress
#print axioms SmashStackBaseQuery.lazy_deadlock

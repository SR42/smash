/-
  Lean 4 companion to model/SmashUffdPublish.tla: userfaultfd mode turned on
  (CompressorThread::uffdInit) while app threads commit, drop and MADV_FREE
  pages.

  In a range registered with smash's uffd for MISSING faults, a MISSING page
  fails every kernel-mode access (EFAULT). Every registered page must end up
  mapped (`P`: written, or the zero page). A lazily freed page (`L`,
  MADV_FREE) is present until the kernel reclaims it, at any moment, which
  leaves it MISSING (`M`).

  Any index type ι of pages, each of one kind:
    commit  fresh arena page, MISSING from the start; one atomic step under
            commit_lock_: check the fd (zero-fill if set), advance
            committed_pages_.
    drop    arena page, present: madvise (M), check the fd, zero-fill if set.
    ext     tracked external page, present: the madvise wrapper chooses the
            advice, madvises, refills (zero-fill if the fd is set and the
            page registered).
  The writer: register the arena (w1); publish the fd under commit_lock_,
  recording which commits are done (w2); zero-fill the MISSING arena pages
  of the recorded commits and every drop page (w3). Once the fd is published
  it registers external pages (ext: unreg -> reg) and zero-fills their holes
  (reg -> filled). The kernel reclaims any `L` page at any time.

  `fix = true`: MADV_FREE becomes DONTNEED (smash never sets g_uffd_off here:
  uffd comes on). `fix = false` (master): only if the fd is published.

  Sequential consistency is assumed: the code's seq_cst fences (after the
  publication, after decommitPages' madvise) and commit_lock_ provide it for
  these accesses; the TLA+ model's SB configurations show what each is for.

  Results:
    • `reachable_safe` — fixed: every reachable state in which all actors are
      done has every registered page mapped; any number of pages of any
      kinds, any interleaving.
    • `master_violates` — master: a reachable final state has a registered
      external page MISSING (MADV_FREE before the publication, registration,
      reclaim).
-/

namespace SmashUffdPublish

inductive Pte where
  | P | M | L
  deriving DecidableEq, Repr

inductive Kind where
  | commit | drop | ext
  deriving DecidableEq, Repr

/-- Writer stage: start, arena registered, fd published, zero-fill pass done. -/
inductive W where
  | w0 | w1 | w2 | w3
  deriving DecidableEq, Repr

/-- Per-page program counter. -/
inductive Pc where
  | p0 | p1 | p2 | p3
  deriving DecidableEq, Repr

/-- External page registration: not yet, registered (holes pending), holes filled. -/
inductive Ex where
  | unreg | reg | filled
  deriving DecidableEq, Repr

open Pte Kind W Pc Ex

/-- The fd is published. -/
def pub : W → Bool
  | w2 => true
  | w3 => true
  | _ => false

@[simp] theorem pub_w0 : pub w0 = false := rfl
@[simp] theorem pub_w1 : pub w1 = false := rfl
@[simp] theorem pub_w2 : pub w2 = true := rfl
@[simp] theorem pub_w3 : pub w3 = true := rfl

/-- UFFDIO_ZEROPAGE: a MISSING page gets the zero page; a present one is skipped. -/
def fill : Pte → Pte
  | M => P
  | x => x

@[simp] theorem fill_P : fill P = P := rfl
@[simp] theorem fill_M : fill M = P := rfl
@[simp] theorem fill_L : fill L = L := rfl
theorem fill_of_ne_L {x : Pte} (h : x ≠ L) : fill x = P := by cases x <;> simp_all

structure Page where
  kind  : Kind
  pte   : Pte
  pc    : Pc
  saw   : Bool
  adv   : Bool
  below : Bool
  ext   : Ex

structure Sys (ι : Type) where
  w  : W
  pg : ι → Page

def initPage (k : Kind) : Page :=
  { kind := k, pte := if k = commit then M else P, pc := p0, saw := false, adv := false,
    below := false, ext := unreg }

def init {ι : Type} (kinds : ι → Kind) : Sys ι := ⟨w0, fun i => initPage (kinds i)⟩

def updPg {ι : Type} [DecidableEq ι] (s : Sys ι) (i : ι) (p : Page) : Sys ι :=
  ⟨s.w, fun j => if j = i then p else s.pg j⟩

/-- Publication under commit_lock_: record which commits are done. -/
def pubPage (p : Page) : Page := if p.kind = commit then { p with below := decide (p.pc = p1) } else p

/-- The zero-fill pass: every drop page, and the commits recorded at the publication. -/
def scanPage (p : Page) : Page :=
  if p.kind = drop ∨ (p.kind = commit ∧ p.below = true) then { p with pte := fill p.pte } else p

-- The page-local steps.
def extRegPage (p : Page) : Page := { p with ext := reg }
def extFillPage (p : Page) : Page := { p with ext := filled, pte := fill p.pte }
def commitPage (w : W) (p : Page) : Page :=
  { p with pc := p1, pte := if pub w then fill p.pte else p.pte }
def dropPage (p : Page) : Page := { p with pc := p1, pte := M }
def checkPage (w : W) (p : Page) : Page := { p with pc := p2, saw := pub w }
def dFillPage (p : Page) : Page := { p with pc := p3, pte := if p.saw then fill p.pte else p.pte }
def decidePage (fix : Bool) (w : W) (p : Page) : Page := { p with pc := p1, adv := fix || pub w }
def madvPage (p : Page) : Page := { p with pc := p2, pte := if p.adv then M else L }
def refillPage (w : W) (p : Page) : Page :=
  { p with pc := p3, pte := if pub w ∧ p.ext ≠ unreg then fill p.pte else p.pte }
def reclaimPage (p : Page) : Page := { p with pte := M }

inductive Step {ι : Type} [DecidableEq ι] (fix : Bool) : Sys ι → Sys ι → Prop where
  | wReg (s : Sys ι) : s.w = w0 → Step fix s ⟨w1, s.pg⟩
  | wPub (s : Sys ι) : s.w = w1 → Step fix s ⟨w2, fun j => pubPage (s.pg j)⟩
  | wScan (s : Sys ι) : s.w = w2 → Step fix s ⟨w3, fun j => scanPage (s.pg j)⟩
  | wExtReg (s : Sys ι) (i : ι) : pub s.w = true → (s.pg i).kind = ext → (s.pg i).ext = unreg →
      Step fix s (updPg s i (extRegPage (s.pg i)))
  | wExtFill (s : Sys ι) (i : ι) : (s.pg i).ext = reg → Step fix s (updPg s i (extFillPage (s.pg i)))
  | cCommit (s : Sys ι) (i : ι) : (s.pg i).kind = commit → (s.pg i).pc = p0 →
      Step fix s (updPg s i (commitPage s.w (s.pg i)))
  | dDrop (s : Sys ι) (i : ι) : (s.pg i).kind = drop → (s.pg i).pc = p0 →
      Step fix s (updPg s i (dropPage (s.pg i)))
  | dCheck (s : Sys ι) (i : ι) : (s.pg i).kind = drop → (s.pg i).pc = p1 →
      Step fix s (updPg s i (checkPage s.w (s.pg i)))
  | dFill (s : Sys ι) (i : ι) : (s.pg i).kind = drop → (s.pg i).pc = p2 →
      Step fix s (updPg s i (dFillPage (s.pg i)))
  | mDecide (s : Sys ι) (i : ι) : (s.pg i).kind = ext → (s.pg i).pc = p0 →
      Step fix s (updPg s i (decidePage fix s.w (s.pg i)))
  | mMadv (s : Sys ι) (i : ι) : (s.pg i).kind = ext → (s.pg i).pc = p1 →
      Step fix s (updPg s i (madvPage (s.pg i)))
  | mRefill (s : Sys ι) (i : ι) : (s.pg i).kind = ext → (s.pg i).pc = p2 →
      Step fix s (updPg s i (refillPage s.w (s.pg i)))
  | reclaim (s : Sys ι) (i : ι) : (s.pg i).pte = L →
      Step fix s (updPg s i (reclaimPage (s.pg i)))

inductive Reach {ι : Type} [DecidableEq ι] (fix : Bool) (kinds : ι → Kind) : Sys ι → Prop where
  | init : Reach fix kinds (init kinds)
  | step {s s' : Sys ι} : Reach fix kinds s → Step fix s s' → Reach fix kinds s'

/-- Registered with smash's uffd: arena pages from w1 on, external pages once registered. -/
def regd (w : W) (p : Page) : Prop := if p.kind = ext then p.ext ≠ unreg else w ≠ w0

/-- Every actor done. -/
def pageDone (p : Page) : Prop :=
  (p.kind = commit → p.pc = p1) ∧ (p.kind = drop → p.pc = p3) ∧ (p.kind = ext → p.pc = p3 ∧ p.ext = filled)

def Done {ι : Type} (s : Sys ι) : Prop := s.w = w3 ∧ ∀ i, pageDone (s.pg i)

def PageInv (w : W) (p : Page) : Prop :=
  p.pte ≠ L ∧
  (p.kind ≠ ext → p.ext = unreg) ∧
  (p.kind = commit →
    (p.pc = p0 → p.pte = M ∧ (pub w = true → p.below = false)) ∧
    (p.pc ≠ p0 → p.pc = p1 ∧ (p.pte = P ∨ pub w = false ∨ (w = w2 ∧ p.below = true)))) ∧
  (p.kind = drop →
    (p.pc = p0 → p.pte = P) ∧
    (p.pc = p2 → (p.saw = true → pub w = true) ∧ (p.saw = false → p.pte = P ∨ w ≠ w3)) ∧
    (p.pc = p3 → p.pte = P ∨ w ≠ w3)) ∧
  (p.kind = ext →
    (p.pc ≠ p0 → p.adv = true) ∧ ((p.pc = p0 ∨ p.pc = p1) → p.pte = P) ∧
    (p.ext ≠ unreg → pub w = true) ∧
    (p.ext ≠ unreg → p.pte = M → p.pc = p2 ∨ p.ext = reg))

def Inv {ι : Type} (s : Sys ι) : Prop := ∀ i, PageInv s.w (s.pg i)

theorem inv_init {ι : Type} (kinds : ι → Kind) : Inv (init kinds) := by
  intro i
  simp only [init, initPage, PageInv]
  cases kinds i <;> simp

theorem inv_upd {ι : Type} [DecidableEq ι] {s : Sys ι} {i : ι} {p : Page}
    (h : Inv s) (hp : PageInv s.w p) : Inv (updPg s i p) := by
  intro j
  simp only [updPg]
  by_cases e : j = i
  · simp [e, hp]
  · simp [e, h j]

-- Each step's effect on one page. `PageInv` unfolds to five conjuncts (no
-- L; kind ≠ ext → ext = none; then one per kind), each closed by simp_all
-- after case splits on the finite fields.
macro "inv_tac" : tactic =>
  `(tactic| (refine ⟨?_, ?_, ?_, ?_, ?_⟩ <;> intros <;> simp_all))

theorem pub_inv {p : Page} (hp : PageInv w1 p) : PageInv w2 (pubPage p) := by
  unfold PageInv at hp ⊢
  obtain ⟨hL, hx, hc, hd, he⟩ := hp
  unfold pubPage
  cases hk : p.kind
  · simp only [↓reduceIte]; cases hpc : p.pc <;> inv_tac
  · simp only [reduceCtorEq, ↓reduceIte]; inv_tac
  · simp only [reduceCtorEq, ↓reduceIte]; inv_tac

theorem scan_inv {p : Page} (hp : PageInv w2 p) : PageInv w3 (scanPage p) := by
  unfold PageInv at hp ⊢
  obtain ⟨hL, hx, hc, hd, he⟩ := hp
  have hP : fill p.pte = P := fill_of_ne_L hL
  unfold scanPage
  cases hk : p.kind
  · cases hb : p.below
    · simp only [reduceCtorEq, false_and, or_self, Bool.false_eq_true, and_false, ↓reduceIte]; inv_tac
    · simp only [reduceCtorEq, and_self, or_true, ↓reduceIte]; inv_tac
  · simp only [true_or, ↓reduceIte]; inv_tac
  · simp only [reduceCtorEq, false_and, or_self, ↓reduceIte]; inv_tac

theorem reg_inv {p : Page} (hp : PageInv w0 p) : PageInv w1 p := by
  unfold PageInv at hp ⊢
  obtain ⟨hL, hx, hc, hd, he⟩ := hp
  inv_tac

theorem extReg_inv {w : W} {p : Page} (hp : PageInv w p) (hw : pub w = true) (hk : p.kind = ext)
    (h0 : p.ext = unreg) : PageInv w (extRegPage p) := by
  unfold PageInv at hp ⊢
  obtain ⟨hL, hx, hc, hd, he⟩ := hp
  simp only [extRegPage]; inv_tac

theorem extFill_inv {w : W} {p : Page} (hp : PageInv w p) (h1 : p.ext = reg) :
    PageInv w (extFillPage p) := by
  unfold PageInv at hp ⊢
  obtain ⟨hL, hx, hc, hd, he⟩ := hp
  have hP : fill p.pte = P := fill_of_ne_L hL
  have hk : p.kind = ext := by
    cases hk : p.kind
    · have := hx (by simp [hk]); simp_all
    · have := hx (by simp [hk]); simp_all
    · rfl
  have hw : pub w = true := (he hk).2.2.1 (by simp [h1])
  simp only [extFillPage]; inv_tac

theorem commit_inv {w : W} {p : Page} (hp : PageInv w p) (hk : p.kind = commit) (h0 : p.pc = p0) :
    PageInv w (commitPage w p) := by
  unfold PageInv at hp ⊢
  obtain ⟨hL, hx, hc, hd, he⟩ := hp
  have hM : p.pte = M := ((hc hk).1 h0).1
  simp only [commitPage]
  cases hw : pub w
  · simp only [Bool.false_eq_true, ite_false]; inv_tac
  · simp only [ite_true, hM, fill_M]; inv_tac

theorem drop_inv {w : W} {p : Page} (hp : PageInv w p) (hk : p.kind = drop) (_h0 : p.pc = p0) :
    PageInv w (dropPage p) := by
  unfold PageInv at hp ⊢
  obtain ⟨hL, hx, hc, hd, he⟩ := hp
  simp only [dropPage]; inv_tac

theorem check_inv {w : W} {p : Page} (hp : PageInv w p) (hk : p.kind = drop) (_h1 : p.pc = p1) :
    PageInv w (checkPage w p) := by
  unfold PageInv at hp ⊢
  obtain ⟨hL, hx, hc, hd, he⟩ := hp
  simp only [checkPage]
  cases w <;> inv_tac

theorem dFill_inv {w : W} {p : Page} (hp : PageInv w p) (hk : p.kind = drop) (h2 : p.pc = p2) :
    PageInv w (dFillPage p) := by
  unfold PageInv at hp ⊢
  obtain ⟨hL, hx, hc, hd, he⟩ := hp
  have hP : fill p.pte = P := fill_of_ne_L hL
  simp only [dFillPage]
  cases hs : p.saw
  · simp only [Bool.false_eq_true, ite_false]; inv_tac
  · simp only [ite_true]; inv_tac

theorem decide_inv {w : W} {p : Page} (hp : PageInv w p) (hk : p.kind = ext) (h0 : p.pc = p0) :
    PageInv w (decidePage true w p) := by
  unfold PageInv at hp ⊢
  obtain ⟨hL, hx, hc, hd, he⟩ := hp
  simp only [decidePage]; inv_tac

theorem madv_inv {w : W} {p : Page} (hp : PageInv w p) (hk : p.kind = ext) (h1 : p.pc = p1) :
    PageInv w (madvPage p) := by
  unfold PageInv at hp ⊢
  obtain ⟨hL, hx, hc, hd, he⟩ := hp
  have ha : p.adv = true := (he hk).1 (by simp [h1])
  simp only [madvPage, ha, ite_true]; inv_tac

theorem refill_inv {w : W} {p : Page} (hp : PageInv w p) (hk : p.kind = ext) (h2 : p.pc = p2) :
    PageInv w (refillPage w p) := by
  unfold PageInv at hp ⊢
  obtain ⟨hL, hx, hc, hd, he⟩ := hp
  have hP : fill p.pte = P := fill_of_ne_L hL
  simp only [refillPage]
  cases hx0 : p.ext
  · have hn : ¬ (pub w = true ∧ unreg ≠ unreg) := fun h => h.2 rfl
    simp only [hn, ite_false]; inv_tac
  · have hw : pub w = true := (he hk).2.2.1 (by simp [hx0])
    have hy : pub w = true ∧ reg ≠ unreg := ⟨hw, by simp⟩
    simp only [hy]; inv_tac
  · have hw : pub w = true := (he hk).2.2.1 (by simp [hx0])
    have hy : pub w = true ∧ filled ≠ unreg := ⟨hw, by simp⟩
    simp only [hy]; inv_tac

theorem inv_step {ι : Type} [DecidableEq ι] {s s' : Sys ι} (h : Inv s) (hs : Step true s s') : Inv s' := by
  cases hs with
  | wReg h0 => exact fun i => by have := h i; rw [h0] at this; exact reg_inv this
  | wPub h1 => exact fun i => by have := h i; rw [h1] at this; exact pub_inv this
  | wScan h2 => exact fun i => by have := h i; rw [h2] at this; exact scan_inv this
  | wExtReg i hw hk h0 => exact inv_upd h (extReg_inv (h i) hw hk h0)
  | wExtFill i h1 => exact inv_upd h (extFill_inv (h i) h1)
  | cCommit i hk h0 => exact inv_upd h (commit_inv (h i) hk h0)
  | dDrop i hk h0 => exact inv_upd h (drop_inv (h i) hk h0)
  | dCheck i hk h1 => exact inv_upd h (check_inv (h i) hk h1)
  | dFill i hk h2 => exact inv_upd h (dFill_inv (h i) hk h2)
  | mDecide i hk h0 => exact inv_upd h (decide_inv (h i) hk h0)
  | mMadv i hk h1 => exact inv_upd h (madv_inv (h i) hk h1)
  | mRefill i hk h2 => exact inv_upd h (refill_inv (h i) hk h2)
  | reclaim i hl => exact absurd hl (h i).1

theorem reachable_inv {ι : Type} [DecidableEq ι] {kinds : ι → Kind} {s : Sys ι}
    (h : Reach true kinds s) : Inv s := by
  induction h with
  | init => exact inv_init kinds
  | step _ hs ih => exact inv_step ih hs

/-- Fixed: once every actor is done, every page registered with smash's uffd is
    mapped, so no kernel-mode access to it can fail with EFAULT. Any number of
    pages of any kinds, any interleaving. -/
theorem reachable_safe {ι : Type} [DecidableEq ι] {kinds : ι → Kind} {s : Sys ι}
    (h : Reach true kinds s) (hd : Done s) : ∀ i, regd s.w (s.pg i) → (s.pg i).pte = P := by
  intro i _
  have hinv := reachable_inv h i
  obtain ⟨hw, hdone⟩ := hd
  have hdi := hdone i
  rw [hw] at hinv
  unfold PageInv at hinv
  unfold pageDone at hdi
  obtain ⟨hL, _, hc, hdr, he⟩ := hinv
  obtain ⟨d1, d2, d3⟩ := hdi
  cases hk : (s.pg i).kind
  · have h1 := d1 hk
    have h2 := ((hc hk).2 (by simp [h1])).2
    simp_all
  · have h3 := (hdr hk).2.2 (d2 hk)
    simp_all
  · obtain ⟨p3, e2⟩ := d3 hk
    have he := he hk
    cases hp : (s.pg i).pte with
    | P => rfl
    | L => exact absurd hp hL
    | M => have := he.2.2.2 (by simp [e2]) hp; simp_all

/-! Master: MADV_FREE before the publication stays lazy; the page is registered
    later, reclaimed by the kernel, and stays MISSING. -/

def one : Unit → Kind := fun _ => ext

theorem master_violates :
    ∃ s : Sys Unit, Reach false one s ∧ Done s ∧ regd s.w (s.pg ()) ∧ (s.pg ()).pte = M := by
  let s0 := init one
  let s1 := updPg s0 () (decidePage false s0.w (s0.pg ()))   -- fd unset: MADV_FREE stays FREE
  let s2 := updPg s1 () (madvPage (s1.pg ()))                -- lazily freed
  let s3 := updPg s2 () (refillPage s2.w (s2.pg ()))         -- not registered: nothing to fill
  let s4 : Sys Unit := ⟨w1, s3.pg⟩                           -- REGISTER the arena
  let s5 : Sys Unit := ⟨w2, fun j => pubPage (s4.pg j)⟩      -- publish the fd
  let s6 : Sys Unit := ⟨w3, fun j => scanPage (s5.pg j)⟩     -- the zero-fill pass
  let s7 := updPg s6 () (extRegPage (s6.pg ()))              -- register e (a tick)
  let s8 := updPg s7 () (extFillPage (s7.pg ()))             -- its holes: e is present
  let s9 := updPg s8 () (reclaimPage (s8.pg ()))             -- the kernel reclaims e: MISSING
  have r1 : Reach false one s1 := .step .init (.mDecide s0 () rfl rfl)
  have r2 : Reach false one s2 := .step r1 (.mMadv s1 () rfl rfl)
  have r3 : Reach false one s3 := .step r2 (.mRefill s2 () rfl rfl)
  have r4 : Reach false one s4 := .step r3 (.wReg s3 rfl)
  have r5 : Reach false one s5 := .step r4 (.wPub s4 rfl)
  have r6 : Reach false one s6 := .step r5 (.wScan s5 rfl)
  have r7 : Reach false one s7 := .step r6 (.wExtReg s6 () rfl rfl rfl)
  have r8 : Reach false one s8 := .step r7 (.wExtFill s7 () rfl)
  have r9 : Reach false one s9 := .step r8 (.reclaim s8 () rfl)
  refine ⟨s9, r9, ⟨rfl, fun u => ?_⟩, ?_, rfl⟩
  · cases u; unfold pageDone; decide
  · unfold regd; decide

end SmashUffdPublish

#print axioms SmashUffdPublish.reachable_safe
#print axioms SmashUffdPublish.master_violates

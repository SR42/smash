/-
  Lean 4 companion to model/SmashReaderLifetime.tla: the lifetime of the uffd
  REMOVE-event reader (compressor_thread.h removeReaderLoop,
  stopRemoveReader, ~CompressorThread, resetForFork).

  The state and steps are the TLA+ module's, except that the app's discard
  count is abstracted away: the app may issue any number of discards
  (unbounded), in the parent or in a fork child.

  Results:
    • `reachable_safe` (the fix): every reachable state satisfies the
      inductive invariant `Inv`. Hence the reader never reads the freed
      object (`uaf` stays false), the object is freed only after the reader
      exited or when there is none (fork child), and a fork child never joins.
    • `destroy_terminates` (the fix): from every reachable state where the
      destructor has started, EVERY path reaches the freed object within 8
      steps (no spurious ppoll return is possible once the eventfd is
      written): the join returns.
    • `discard_answered` (the fix): from every reachable state where a
      discard madvise waits, every path answers it within 10 steps (stop()
      does not stop the reader).
    • Witnesses (concrete paths from an initial state):
      `detached_uaf` (master: the reader reads the freed object),
      `stopkills_hangs` (stop() stops the reader: a discard is never
      answered, no step is enabled), `noforkreset_hangs` (a fork child
      without the resetForFork part joins a reader it does not have).

  Everything is decided by `decide +kernel` over the finite state space.
  Every match is exhaustive (a wildcard arm elaborates through
  Classical.choice).
-/

namespace SmashReaderLifetime

inductive Obj where | live | freed deriving DecidableEq, Repr
inductive RPc where | none | top | poll | check | read | handle | exit deriving DecidableEq, Repr
inductive APc where | idle | wait | done deriving DecidableEq, Repr
inductive DPc where | idle | join | free | done deriving DecidableEq, Repr

structure S where
  child    : Bool
  obj      : Obj
  rpc      : RPc
  stopf    : Bool
  wake     : Bool
  pending  : Bool
  apc      : APc
  stopped  : Bool
  dpc      : DPc
  joinable : Bool
  uaf      : Bool
  deriving DecidableEq, Repr

structure Cfg where
  join      : Bool   -- the fix: eventfd wake + join in the destructor
  stopKills : Bool   -- the wrong fix: stop() stops the reader
  forkReset : Bool   -- resetForFork clears joinable

def fixedCfg : Cfg := ⟨true, false, true⟩
def detachedCfg : Cfg := ⟨false, false, true⟩
def stopKillsCfg : Cfg := ⟨true, true, true⟩
def noForkResetCfg : Cfg := ⟨true, false, false⟩

def isFreed : Obj → Bool
  | .live => false
  | .freed => true

def initState (c : Cfg) (child : Bool) : S :=
  { child, obj := .live, rpc := if child then .none else .top, stopf := false, wake := false,
    pending := false, apc := .idle, stopped := false, dpc := .idle,
    joinable := if child then (c.join && !c.forkReset) else c.join, uaf := false }

def touch (s : S) : Bool := s.uaf || isFreed s.obj

/-- The app's steps (the heap is live). -/
def appNext (c : Cfg) (s : S) : List S :=
  match s.apc with
  | .idle =>
      (match s.obj with
       | .live => [if s.child then s else { s with pending := true, apc := .wait }]
       | .freed => []) ++
      (if s.stopped then [] else
        [if c.stopKills && c.join && !s.child then { s with stopped := true, stopf := true, wake := true }
         else { s with stopped := true }]) ++
      [{ s with apc := .done }]
  | .wait => if s.pending then [] else [{ s with apc := .idle }]
  | .done => []

/-- The destructor's steps (after the app finished). -/
def destroyNext (s : S) : List S :=
  match s.dpc with
  | .idle =>
      (match s.apc with
       | .done => [if s.joinable then { s with stopf := true, wake := true, dpc := .join }
                   else { s with dpc := .free }]
       | .idle => []
       | .wait => [])
  | .join =>
      (match s.rpc with
       | .exit => [{ s with dpc := .free, joinable := false }]
       | .none => [] | .top => [] | .poll => [] | .check => [] | .read => [] | .handle => [])
  | .free => [{ s with obj := .freed, dpc := .done }]
  | .done => [s]   -- the end (stutter)

/-- The reader's steps. `fair = true` leaves out the spurious ppoll return
    (EINTR with nothing pending and no wake), which no fair path needs. -/
def readerNext (c : Cfg) (fair : Bool) (s : S) : List S :=
  match s.rpc with
  | .none => []
  | .top => [{ s with rpc := .poll, uaf := touch s }]
  | .poll =>   -- returns: an event, the eventfd, or EINTR
      if s.pending || s.wake || !fair then [{ s with rpc := .check }] else []
  | .check =>
      [{ s with uaf := touch s,
                rpc := if c.join && s.stopf then .exit else if s.pending then .read else .top }]
  | .read => [{ s with uaf := touch s, pending := false, rpc := .handle }]
  | .handle => [{ s with uaf := touch s, rpc := .top }]
  | .exit => []

def next (c : Cfg) (s : S) : List S := appNext c s ++ destroyNext s ++ readerNext c false s

/-- Every step but the spurious ppoll return. -/
def fairNext (c : Cfg) (s : S) : List S := appNext c s ++ destroyNext s ++ readerNext c true s

inductive Reachable (c : Cfg) : S → Prop where
  | init (child : Bool) : Reachable c (initState c child)
  | step {s t : S} : Reachable c s → t ∈ next c s → Reachable c t

/-! ### The invariant (the fix) -/

def isDone : DPc → Bool
  | .done => true | .idle => false | .join => false | .free => false
def isIdleD : DPc → Bool
  | .idle => true | .join => false | .free => false | .done => false
def isJoin : DPc → Bool
  | .join => true | .idle => false | .free => false | .done => false
def isFreeOrDone : DPc → Bool
  | .free => true | .done => true | .idle => false | .join => false
def isNoneOrExit : RPc → Bool
  | .none => true | .exit => true
  | .top => false | .poll => false | .check => false | .read => false | .handle => false
def isNone : RPc → Bool
  | .none => true
  | .exit => false | .top => false | .poll => false | .check => false | .read => false | .handle => false
def isExit : RPc → Bool
  | .exit => true
  | .none => false | .top => false | .poll => false | .check => false | .read => false | .handle => false
def isWait : APc → Bool
  | .wait => true | .idle => false | .done => false
def isADone : APc → Bool
  | .done => true | .idle => false | .wait => false

def Inv (s : S) : Bool :=
  !s.uaf &&
  (isFreed s.obj == isDone s.dpc) &&
  (!isFreeOrDone s.dpc || isNoneOrExit s.rpc) &&
  (!s.child || (isNone s.rpc && !s.joinable && !s.pending && !isWait s.apc && !isJoin s.dpc)) &&
  (s.child || ((!isIdleD s.dpc || s.joinable) && (!isJoin s.dpc || s.joinable) &&
               (!isFreeOrDone s.dpc || !s.joinable) && !isNone s.rpc)) &&
  (!s.stopf || !isIdleD s.dpc) && (s.wake == s.stopf) && (!isJoin s.dpc || s.stopf) &&
  (!isExit s.rpc || s.stopf) &&
  (!s.pending || isWait s.apc) &&
  (isADone s.apc || isIdleD s.dpc)

/-! ### The finite state space -/

def bools : List Bool := [false, true]
def objs : List Obj := [.live, .freed]
def rpcs : List RPc := [.none, .top, .poll, .check, .read, .handle, .exit]
def apcs : List APc := [.idle, .wait, .done]
def dpcs : List DPc := [.idle, .join, .free, .done]

def allStates : List S :=
  bools.flatMap fun child => objs.flatMap fun obj => rpcs.flatMap fun rpc =>
  bools.flatMap fun stopf => bools.flatMap fun wake => bools.flatMap fun pending =>
  apcs.flatMap fun apc => bools.flatMap fun stopped => dpcs.flatMap fun dpc =>
  bools.flatMap fun joinable => bools.map fun uaf =>
    { child, obj, rpc, stopf, wake, pending, apc, stopped, dpc, joinable, uaf }

/-- `List.all` gives its predicate on each member (proved here by recursion,
    without the library's simp-based lemma). -/
theorem all_mem {α : Type} {p : α → Bool} : ∀ {l : List α}, l.all p = true → ∀ {a : α}, a ∈ l → p a = true
  | x :: xs, h, a, m => by
      have h' : (p x && xs.all p) = true := h
      cases hx : p x with
      | false => rw [hx] at h'; exact (Bool.false_ne_true (h' : false = true)).elim
      | true =>
          rw [hx] at h'
          cases m with
          | head => exact hx
          | tail _ m' => exact all_mem (h' : xs.all p = true) m'

theorem mem_bools (b : Bool) : b ∈ bools := by cases b <;> decide
theorem mem_objs (o : Obj) : o ∈ objs := by cases o <;> decide
theorem mem_rpcs (r : RPc) : r ∈ rpcs := by cases r <;> decide
theorem mem_apcs (a : APc) : a ∈ apcs := by cases a <;> decide
theorem mem_dpcs (d : DPc) : d ∈ dpcs := by cases d <;> decide

theorem mem_fm {α β : Type} {f : α → List β} {b : β} :
    ∀ {l : List α} {a : α}, a ∈ l → b ∈ f a → b ∈ l.flatMap f
  | _ :: _, _, .head _, hb => by rw [List.flatMap_cons]; exact List.mem_append_left _ hb
  | _ :: _, _, .tail _ h, hb => by rw [List.flatMap_cons]; exact List.mem_append_right _ (mem_fm h hb)

theorem mem_mp {α β : Type} {f : α → β} : ∀ {l : List α} {a : α}, a ∈ l → f a ∈ l.map f
  | _ :: _, _, .head _ => .head _
  | _ :: _, _, .tail _ h => .tail _ (mem_mp h)

theorem mem_allStates (s : S) : s ∈ allStates :=
  match s with
  | { child, obj, rpc, stopf, wake, pending, apc, stopped, dpc, joinable, uaf } =>
    mem_fm (mem_bools child) <| mem_fm (mem_objs obj) <| mem_fm (mem_rpcs rpc) <|
    mem_fm (mem_bools stopf) <| mem_fm (mem_bools wake) <| mem_fm (mem_bools pending) <|
    mem_fm (mem_apcs apc) <| mem_fm (mem_bools stopped) <| mem_fm (mem_dpcs dpc) <|
    mem_fm (mem_bools joinable) <| mem_mp (f := fun uaf =>
      ({ child, obj, rpc, stopf, wake, pending, apc, stopped, dpc, joinable, uaf } : S)) (mem_bools uaf)

/-- The invariant is inductive for the fix (checked over every state). -/
def invStepOK : Bool :=
  allStates.all fun s => !Inv s || (next fixedCfg s).all Inv

theorem invStepOK_true : invStepOK = true := by decide +kernel

theorem inv_init (child : Bool) : Inv (initState fixedCfg child) = true := by
  cases child <;> decide

theorem inv_step {s t : S} (hs : Inv s = true) (ht : t ∈ next fixedCfg s) : Inv t = true := by
  have h := invStepOK_true
  unfold invStepOK at h
  have hs' := all_mem h (mem_allStates s)
  rw [hs] at hs'
  exact all_mem (hs' : (next fixedCfg s).all Inv = true) ht

theorem reachable_inv {s : S} (h : Reachable fixedCfg s) : Inv s = true := by
  induction h with
  | init child => exact inv_init child
  | step _ ht ih => exact inv_step ih ht

/-- The fix: the reader never reads the freed object. -/
theorem reachable_safe {s : S} (h : Reachable fixedCfg s) : s.uaf = false := by
  have hi := reachable_inv h
  unfold Inv at hi
  cases hu : s.uaf
  · rfl
  · rw [hu] at hi; exact (Bool.false_ne_true (hi : false = true)).elim

/-! ### Every path terminates (bounded, all branches) -/

/-- Every path (spurious ppoll returns left out) from s reaches `goal` within
    k steps, and none gets stuck before it. -/
def allReach (c : Cfg) (goal : S → Bool) : Nat → S → Bool
  | 0, s => goal s
  | k + 1, s => goal s ||
      (!(fairNext c s).isEmpty && (fairNext c s).all (allReach c goal k))

def destroyOK : Bool :=
  allStates.all fun s => !Inv s || isIdleD s.dpc ||
    allReach fixedCfg (fun t => isFreed t.obj) 8 s

theorem destroyOK_true : destroyOK = true := by decide +kernel

/-- The fix: once the destructor started, every path frees the object within
    8 steps (the join returns), from every reachable state. -/
theorem destroy_terminates {s : S} (h : Reachable fixedCfg s) (hd : isIdleD s.dpc = false) :
    allReach fixedCfg (fun t => isFreed t.obj) 8 s = true := by
  have h1 := destroyOK_true
  unfold destroyOK at h1
  have h2 := all_mem h1 (mem_allStates s)
  rw [reachable_inv h, hd] at h2
  exact h2

def answerOK : Bool :=
  allStates.all fun s => !Inv s || !isWait s.apc ||
    allReach fixedCfg (fun t => !isWait t.apc) 10 s

theorem answerOK_true : answerOK = true := by decide +kernel

/-- The fix: a waiting discard madvise is answered on every path within 10
    steps, from every reachable state (stop() leaves the reader running). -/
theorem discard_answered {s : S} (h : Reachable fixedCfg s) (hw : isWait s.apc = true) :
    allReach fixedCfg (fun t => !isWait t.apc) 10 s = true := by
  have h1 := answerOK_true
  unfold answerOK at h1
  have h2 := all_mem h1 (mem_allStates s)
  rw [reachable_inv h, hw] at h2
  exact h2

/-! ### Witnesses (the variants that fail) -/

/-- Some path of length ≤ k from s reaches `goal`. -/
def existsPath (c : Cfg) (goal : S → Bool) : Nat → S → Bool
  | 0, s => goal s
  | k + 1, s => goal s || (next c s).any (existsPath c goal k)

/-- Master (detached reader, no join): the reader reads the freed object. -/
theorem detached_uaf : existsPath detachedCfg (fun t => t.uaf) 6 (initState detachedCfg false) = true := by
  decide +kernel

/-- stop() stops the reader: a discard madvise waits with no step enabled. -/
theorem stopkills_hangs :
    existsPath stopKillsCfg (fun t => isWait t.apc && (next stopKillsCfg t).isEmpty) 8
      (initState stopKillsCfg false) = true := by
  decide +kernel

/-- No resetForFork part: a fork child's destructor waits for a join that
    never returns (no step enabled). -/
theorem noforkreset_hangs :
    existsPath noForkResetCfg (fun t => isJoin t.dpc && (next noForkResetCfg t).isEmpty) 4
      (initState noForkResetCfg true) = true := by
  decide +kernel

#print axioms reachable_safe
#print axioms destroy_terminates
#print axioms discard_answered
#print axioms detached_uaf
#print axioms stopkills_hangs
#print axioms noforkreset_hangs

end SmashReaderLifetime

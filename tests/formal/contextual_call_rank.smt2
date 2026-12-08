; Contextual scalar call-rank proof, modeling callee < caller.
; Scope: finite directed call chains using nonnegative function indices;
; an admitted edge must strictly decrease the index. Assumes the compiler
; checks every call edge and preserves indices in emission. This proves
; absence of recursive call cycles, not termination of arbitrary programs.
; Run: z3 -smt2 contextual_call_rank.smt2
; Expected: four unsat, then sat (non-strict-edge negative control).
(set-logic QF_LIA)
(declare-const start Int)
(declare-const caller Int)
(declare-const callee Int)
(declare-const depth Int)
; Base of the path invariant: rank + traversed edges <= starting rank.
(push)
(assert (>= start 0))
(assert (= caller start))
(assert (= depth 0))
(assert (> (+ caller depth) start))
(check-sat)
(pop)
; Inductive step for any path length and any admitted call edge.
(push)
(assert (>= callee 0))
(assert (>= depth 0))
(assert (<= (+ caller depth) start))
(assert (< callee caller))
(assert (> (+ callee (+ depth 1)) start))
(check-sat)
(pop)
; A nonempty admitted path cannot return to its starting function.
(push)
(assert (>= depth 1))
(assert (<= (+ caller depth) start))
(assert (= caller start))
(check-sat)
(pop)
; Every admitted path has at most starting-rank edges.
(push)
(assert (>= caller 0))
(assert (<= (+ caller depth) start))
(assert (> depth start))
(check-sat)
(pop)
; Mutation: <= instead of < admits a self-call, breaking the invariant.
(push)
(assert (>= start 0))
(assert (= caller start))
(assert (= callee caller))
(assert (<= callee caller))
(assert (> (+ callee 1) start))
(check-sat)
(pop)

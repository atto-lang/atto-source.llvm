; Abstract atomic refinement obligations for NativeActorReceiveFence.hpp.
; Count model: valid identity, capacity n > 0, one move-only lease per admission.
; Does not establish C++ memory ordering, fairness, owner identity or coordinator wiring.
(set-logic QF_LIA)
(declare-const n Int)
(declare-const active Int)
(declare-const stop Int) ; 0 live, 1 graceful, 2 forced
(declare-const hook Int) ; 0 not started, 1 active, 2 finished
(declare-const action Int) ; 0 enter, 1 release, 2 graceful, 3 force, 4 begin, 5 finish
(define-fun inv ((a Int) (s Int) (h Int)) Bool
  (and (> n 0) (<= 0 a) (<= a n) (<= 0 s) (<= s 2) (<= 0 h) (<= h 2)
       (=> (= s 0) (= h 0)) (=> (> h 0) (and (> s 0) (= a 0)))))
(define-fun ready ((a Int) (s Int) (h Int)) Bool
  (and (> s 0) (= a 0) (distinct h 1) (or (= s 2) (= h 2))))
(define-fun guard () Bool
  (or (and (= action 0) (= stop 0) (< active n))
      (and (= action 1) (> active 0))
      (= action 2) (= action 3)
      (and (= action 4) (= stop 1) (= active 0) (= hook 0))
      (and (= action 5) (= hook 1))))
(define-fun na () Int (+ active (ite (= action 0) 1 (ite (= action 1) (- 1) 0))))
(define-fun ns () Int (ite (= action 3) 2 (ite (and (= action 2) (= stop 0)) 1 stop)))
(define-fun nh () Int (ite (= action 4) 1 (ite (= action 5) 2 hook)))
(assert (> n 0))
; Initialization.
(push) (assert (not (inv 0 0 0))) (check-sat) (pop)
(assert (inv active stop hook))
; Induction over every admitted atomic operation; denied operations stutter.
(push) (assert guard) (assert (not (inv na ns nh))) (check-sat) (pop)
; No admission after STOP.
(push) (assert guard) (assert (> stop 0)) (assert (= action 0)) (check-sat) (pop)
; Lifecycle and hook phase cannot go backwards.
(push) (assert guard) (assert (or (< ns stop) (< nh hook))) (check-sat) (pop)
; No begin while receivers remain or while teardown already started.
(push) (assert guard) (assert (= action 4)) (assert (or (> active 0) (> hook 0))) (check-sat) (pop)
; No physical reclamation with active lease or running teardown.
(push) (assert (ready active stop hook)) (assert (or (> active 0) (= hook 1))) (check-sat) (pop)
; Once ready, no allowed transition can invalidate readiness.
(push) (assert guard) (assert (ready active stop hook)) (assert (not (ready na ns nh))) (check-sat) (pop)
; Force cannot terminate an already-running teardown callback.
(push) (assert guard) (assert (= action 3)) (assert (= hook 1)) (assert (ready na ns nh)) (check-sat) (pop)
; After STOP, each actual release decreases outstanding work exactly once.
(push) (assert guard) (assert (> stop 0)) (assert (= action 1)) (assert (distinct na (- active 1))) (check-sat) (pop)
; Nonvacuity: maximum supported capacity can saturate, and forced stop can drain.
(push) (assert (= n 4096)) (assert (= active 4095)) (assert (= action 0)) (assert guard) (assert (= na n)) (check-sat) (pop)
(push) (assert (= stop 2)) (assert (= active 1)) (assert (= hook 0)) (assert (= action 1)) (assert guard) (assert (ready na ns nh)) (check-sat) (pop)
; Negative controls: weakened rules have counterexamples.
; Permit an admission after STOP; a fresh lease increases outstanding work.
(push) (assert (> stop 0)) (assert (< active n)) (assert (= action 0)) (assert (> na active)) (check-sat) (pop)
; Permit teardown despite an outstanding receive: violates the inductive invariant.
(push) (assert (= stop 1)) (assert (> active 0)) (assert (= hook 0)) (assert (= action 4)) (assert (not (inv na ns nh))) (check-sat) (pop)
; Allow forced STOP to become graceful: loses established readiness.
(push) (assert (= stop 2)) (assert (= hook 0)) (assert (ready active stop hook)) (assert (not (ready active 1 hook))) (check-sat) (pop)
; Ignore running teardown on forced STOP: incorrectly permits reclamation.
(push) (assert (= stop 2)) (assert (= active 0)) (assert (= hook 1)) (assert (not (ready active stop hook))) (check-sat) (pop)

(set-logic QF_LIA)
; Abstract streaming Boolean partition. Prefix counts and a selected-subject
; write count, with an admitted normal arm contributing exactly one write.
; Induction assumes each admitted arm is fixed, exact int, and terminal.
(declare-const t Int)
(declare-const f Int)
(declare-const w Int)
(declare-const subject Bool)
(declare-const pattern Bool)
(declare-const guard Bool)
(declare-const fixed Bool)
(declare-const exact Bool)
(declare-const terminal Bool)
(define-fun invariant () Bool
  (and (<= 0 t) (<= t 1) (<= 0 f) (<= f 1)
       (= w (ite subject t f))))
(define-fun admit () Bool
  (and (not guard) fixed exact terminal (= (ite pattern t f) 0)))
(define-fun next-t () Int (+ t (ite pattern 1 0)))
(define-fun next-f () Int (+ f (ite pattern 0 1)))
(define-fun next-w () Int (+ w (ite (= subject pattern) 1 0)))
; Base case.
(push)
(assert (= t 0)) (assert (= f 0)) (assert (= w 0))
(assert (not invariant)) (check-sat) (pop)
; Admitted step preserves count bounds and exact selected-write invariant.
(push)
(assert invariant) (assert admit)
(assert (not (and (<= 0 next-t) (<= next-t 1)
                  (<= 0 next-f) (<= next-f 1)
                  (= next-w (ite subject next-t next-f)))))
(check-sat) (pop)
; Full coverage implies exactly one selected write, for either subject.
(push)
(assert invariant) (assert (= t 1)) (assert (= f 1))
(assert (not (= w 1))) (check-sat) (pop)
; A complete admitted prefix cannot admit any further arm.
(push)
(assert invariant) (assert (= t 1)) (assert (= f 1)) (assert admit)
(check-sat) (pop)
; Rejected arm shapes cannot be admitted.
(push)
(assert admit) (assert (or guard (not fixed) (not exact) (not terminal)))
(check-sat) (pop)
; A selected admitted arm cannot execute a second selected write.
(push)
(assert invariant) (assert admit) (assert (= subject pattern))
(assert (not (and (= w 0) (= next-w 1)))) (check-sat) (pop)
; Controls: dropping full coverage permits no selected write.
(push)
(assert invariant) (assert (= t 1)) (assert (= f 0)) (assert (= w 0))
(check-sat) (pop)
; Dropping duplicate rejection permits two selected writes.
(push)
(assert invariant) (assert (= t 1)) (assert subject) (assert pattern)
(assert (= next-w 2)) (check-sat) (pop)
; A nonterminal selected arm contributes no write even with full coverage.
(push)
(assert invariant) (assert (= t 1)) (assert (= f 1))
(assert (not terminal)) (assert (= (- w 1) 0)) (check-sat) (pop)

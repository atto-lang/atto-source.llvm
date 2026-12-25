; Abstract atomic allocation/free model. No runtime or concurrency refinement.
(set-logic QF_LIA)
(declare-const l Int)
(declare-const c Int)
(declare-const b Int)
(declare-const r Int)
(declare-const o Int)
(declare-const n Int)
(declare-const nc Int)
(declare-const actualFree Bool)
(define-fun max () Int 9223372036854775807)
(define-fun valid ((live Int) (commit Int) (objects Int)) Bool
  (and (<= 0 live) (<= live commit) (<= commit b) (<= b r) (<= r max)
       (<= 0 objects) (<= objects live) (= (= live 0) (= objects 0))))
(assert (valid l c o))
(define-fun alloc () Bool (and (> n 0) (<= c nc) (<= (+ l n) nc) (<= nc b)))
; Allocation admits only a live-block debit that fits the effective commitment.
(push) (assert alloc) (assert (not (valid (+ l n) nc (+ o 1)))) (check-sat) (pop)
; A release must correspond to an actual live block; abstract remaining-block bound.
(define-fun release () Bool (and actualFree (> n 0) (<= n l) (> o 0)
  (<= (- o 1) (- l n)) (= (= (- o 1) 0) (= (- l n) 0))))
(push) (assert release) (assert (not (valid (- l n) c (- o 1)))) (check-sat) (pop)
; Denial preserves all observable fields.
(define-fun nextL () Int (ite alloc (+ l n) l))
(define-fun nextC () Int (ite alloc nc c))
(define-fun nextO () Int (ite alloc (+ o 1) o))
(push) (assert (not alloc)) (assert (or (distinct nextL l) (distinct nextC c) (distinct nextO o))) (check-sat) (pop)
; Exact inverse release restores live charge and object count, not commitment.
(push) (assert alloc) (assert (or (distinct (- (+ l n) n) l) (distinct (- (+ o 1) 1) o))) (check-sat) (pop)
; Missing capacity guard admits overcommit; failed-allocation mutation changes live charge.
(push) (assert (and (> n 0) (<= c nc) (<= (+ l n) nc) (> nc b))) (check-sat) (pop)
(push) (assert (and (not alloc) (> n 0) (distinct (+ l n) l))) (check-sat) (pop)
; Healthy allocation/free may retain more capacity at the end.
(push) (assert (and alloc (= l 0) (= o 0) (> nc c))) (check-sat) (pop)

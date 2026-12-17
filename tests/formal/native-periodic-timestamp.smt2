; Mathematical quotient/product model of NativePeriodicRelease.h.
; Exact integer arithmetic; not a proof of machine code or concurrency.
(set-logic QF_NIA)
(set-option :timeout 5000)
(declare-const e Int)
(declare-const n Int)
(declare-const p Int)
(declare-const q Int)
(declare-const c Int)
(declare-const r Int)
(declare-const s Int)
(declare-const i Int)
(define-fun M () Int 9223372036854775807)
(define-fun domain () Bool (and (<= 0 e) (<= e n) (<= n M) (<= 1 p) (<= p M)
  (<= 0 q) (<= 0 c) (<= 0 r) (< r p) (<= 0 s) (< s p)
  (= (- n e) (+ (* q p) r)) (= (- M e) (+ (* c p) s))))
; Quotient ordering and upper bound, used by the cursor proof.
(push) (assert domain) (assert (or (> q c) (> c M))) (check-sat) (pop)
; Admitted index implies representable unsigned multiply/add and signed timestamp.
(push) (assert domain) (assert (<= 1 i)) (assert (<= i c))
(assert (or (< (* i p) 0) (> (* i p) M) (> (+ e (* i p)) M))) (check-sat) (pop)
; Capacity is maximal: a larger nonnegative index cannot fit.
(push) (assert domain) (assert (> i c)) (assert (<= (+ e (* i p)) M)) (check-sat) (pop)
; The due release is no later than now, and its successor is strictly later.
(push) (assert domain) (assert (or (> (+ e (* q p)) n) (<= (+ e (* (+ q 1) p)) n))) (check-sat) (pop)
; Mutation: permitting index one greater than cap can overflow timestamp.
(push) (assert domain) (assert (= i (+ c 1))) (assert (> (+ e (* i p)) M)) (check-sat) (pop)
; Mutation: using due+1 as due advances into the future.
(push) (assert domain) (assert (= i (+ q 1))) (assert (> (+ e (* i p)) n)) (check-sat) (pop)

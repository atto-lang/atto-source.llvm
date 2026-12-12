; Integer induction on the bit-prefix decomposition. P abstracts q*d.
; This model proves the recurrence, not compiler lowering.
(set-logic QF_LIA)
(declare-const d Int)
(declare-const r Int)
(declare-const p Int)
(declare-const prefix Int)
(declare-const b Int)
(define-fun t () Int (+ (* 2 r) b))
(define-fun c () Int (ite (>= t d) 1 0))
(define-fun inc () Int (ite (= c 1) d 0))
(define-fun rnext () Int (- t inc))
(define-fun pnext () Int (+ (* 2 p) inc))
(define-fun nextprefix () Int (+ (* 2 prefix) b))
(assert (and (<= 1 d) (<= d 65536) (<= 0 r) (< r d) (<= 0 p) (= prefix (+ p r)) (<= 0 b) (<= b 1) (<= nextprefix 9223372036854775807)))
; Invariant preservation and signed bounds.
(push) (assert (distinct nextprefix (+ pnext rnext))) (check-sat) (pop)
(push) (assert (or (< rnext 0) (>= rnext d))) (check-sat) (pop)
(push) (assert (or (< pnext 0) (> pnext nextprefix))) (check-sat) (pop)
(push) (assert (or (< t 0) (> t 131071))) (check-sat) (pop)
(push) (assert (or (< rnext 0) (> rnext 9223372036854775807) (> pnext 9223372036854775807))) (check-sat) (pop)
; Base prefix decomposition, p=0 and r=0 for prefix zero.
(push) (assert (= prefix 0)) (assert (or (distinct p 0) (distinct r 0))) (check-sat) (pop)
; Both branch controls.
(push) (assert (and (= prefix 1) (= p 0) (= r 1) (= d 2) (= b 0) (= c 1) (= rnext 0))) (check-sat) (pop)
(push) (assert (and (= prefix 0) (= d 2) (= b 1) (= c 0) (= rnext 1))) (check-sat) (pop)

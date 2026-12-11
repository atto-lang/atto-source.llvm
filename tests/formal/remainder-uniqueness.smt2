; Lemmas for connecting restoring division to the unique Euclidean remainder.
; These reason about mathematical integers, not machine instructions.
(set-logic QF_NIA)
(set-option :timeout 5000)
(declare-const d Int)
(declare-const a Int)
(declare-const b Int)
(declare-const x Int)
(declare-const y Int)
(assert (and (>= d 1) (<= d 65536)))
; Distinct ordered quotient products must differ by at least d.
(push) (assert (> a b)) (assert (< (- (* a d) (* b d)) d)) (check-sat) (pop)
; A doubled quotient plus a branch bit reconstructs the next product.
(push) (assert (or (= x 0) (= x 1))) (assert (distinct (* (+ (* 2 a) x) d) (+ (* 2 (* a d)) (* x d)))) (check-sat) (pop)
; Euclidean uniqueness, using the product-separation lemma.
(push) (assert (and (<= 0 x) (< x d) (<= 0 y) (< y d) (= (+ a x) (+ b y))))
(assert (or (= a b) (>= (- a b) d) (>= (- b a) d))) (assert (distinct x y)) (check-sat) (pop)
; Controls: removing the remainder bound admits distinct representatives.
(push) (assert (= d 2)) (assert (= a 2)) (assert (= b 0)) (assert (= x 0)) (assert (= y 2)) (assert (= (+ a x) (+ b y))) (check-sat) (pop)
; Both valid equal representatives exist.
(push) (assert (= d 65536)) (assert (= a b)) (assert (= x 65535)) (assert (= x y)) (check-sat) (pop)

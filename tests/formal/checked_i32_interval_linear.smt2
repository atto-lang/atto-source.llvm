; Signed i32 interval endpoint laws. Mathematical integers, not LLVM refinement.
(set-logic QF_LIA)
(define-fun i32 ((x Int)) Bool (and (<= (- 2147483648) x) (<= x 2147483647)))
(define-fun contains ((lo Int) (hi Int) (v Int)) Bool (and (<= lo v) (<= v hi)))
(declare-const al Int)
(declare-const ah Int)
(declare-const bl Int)
(declare-const bh Int)
(declare-const a Int)
(declare-const b Int)
(assert (and (i32 al) (i32 ah) (i32 bl) (i32 bh) (contains al ah a) (contains bl bh b)))
; Addition endpoints are sound.
(push) (assert (not (contains (+ al bl) (+ ah bh) (+ a b)))) (check-sat) (pop)
; Subtraction endpoints are sound.
(push) (assert (not (contains (- al bh) (- ah bl) (- a b)))) (check-sat) (pop)
; Negation reverses endpoints.
(push) (assert (not (contains (- ah) (- al) (- a)))) (check-sat) (pop)
; Checked addition: both interval endpoints in range imply all sums in range.
(push) (assert (and (i32 (+ al bl)) (i32 (+ ah bh)))) (assert (not (i32 (+ a b)))) (check-sat) (pop)
; Checked subtraction: both interval endpoints in range imply all differences in range.
(push) (assert (and (i32 (- al bh)) (i32 (- ah bl)))) (assert (not (i32 (- a b)))) (check-sat) (pop)
; Checked negation: both interval endpoints in range imply all negations in range.
(push) (assert (and (i32 (- ah)) (i32 (- al)))) (assert (not (i32 (- a)))) (check-sat) (pop)
; Strict comparison: separated endpoint intervals imply a < b.
(push) (assert (< ah bl)) (assert (>= a b)) (check-sat) (pop)
; Strict comparison false: separated endpoint intervals imply a >= b.
(push) (assert (>= al bh)) (assert (< a b)) (check-sat) (pop)
; A convex hull retains both branch values.
(define-fun lo () Int (ite (<= al bl) al bl))
(define-fun hi () Int (ite (>= ah bh) ah bh))
(push) (assert (not (and (contains lo hi a) (contains lo hi b)))) (check-sat) (pop)
; Negative controls: wrong subtraction endpoint pairing loses a valid difference.
(push) (assert (= al 0)) (assert (= ah 1)) (assert (= bl 0)) (assert (= bh 1)) (assert (= a 0)) (assert (= b 1)) (assert (not (contains (- al bl) (- ah bh) (- a b)))) (check-sat) (pop)
; Checking only lower addition endpoint misses a positive overflow.
(push) (assert (= al 0)) (assert (= ah 2147483647)) (assert (= bl 1)) (assert (= bh 1)) (assert (= a ah)) (assert (i32 (+ al bl))) (assert (not (i32 (+ a b)))) (check-sat) (pop)
; Negating the minimum signed value cannot fit.
(push) (assert (= a (- 2147483648))) (assert (not (i32 (- a)))) (check-sat) (pop)

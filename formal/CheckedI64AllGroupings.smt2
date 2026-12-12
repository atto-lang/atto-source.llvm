; Exact mathematical checked signed i64 addition; pure operands only.
; 0 value, 1 intermediate overflow, 2 final overflow.
(set-logic QF_LIA)
(define-fun lo () Int (- 9223372036854775808))
(define-fun hi () Int 9223372036854775807)
(define-fun fits ((x Int)) Bool (and (<= lo x) (<= x hi)))
(declare-const a Int)
(declare-const b Int)
(declare-const c Int)
(assert (and (fits a) (fits b) (fits c)))
(define-fun total () Int (+ a b c))
(define-fun ab () Bool (fits (+ a b)))
(define-fun bc () Bool (fits (+ b c)))
(define-fun ac () Bool (fits (+ a c)))
(define-fun status ((prefix Bool)) Int (ite (not prefix) 1 (ite (fits total) 0 2)))
(define-fun all-same () Bool (= (status ab) (status bc) (status ac)))
; For all six permutations, exactly three possible first pairings exist.
(push) (assert (distinct all-same (= ab bc ac))) (check-sat) (pop)
; If the exact total fits, at least one first pairing fits.
(push) (assert (fits total)) (assert (not (or ab bc ac))) (check-sat) (pop)
; If any ordering succeeds, all succeed exactly when every prefix fits.
(push) (assert (= (status ab) 0)) (assert (distinct all-same (and ab bc ac))) (check-sat) (pop)
; Final overflow does not justify changing first-fault ordinal.
(push) (assert (not (fits total))) (assert (distinct (status ab) (status bc))) (check-sat) (pop)
; A successful ordering can coexist with a failing alternative.
(push) (assert (= (status ab) 0)) (assert (= (status ac) 1)) (check-sat) (pop)
; Nonvacuity for all orderings succeeding and all first pairings overflowing.
(push) (assert (= (status ab) 0)) (assert all-same) (check-sat) (pop)
(push) (assert (not (or ab bc ac))) (check-sat) (pop)

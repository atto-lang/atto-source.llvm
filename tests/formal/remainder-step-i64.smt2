; One restoring-division step, all admitted divisors, exact 64-bit words.
(set-logic QF_BV)
(declare-const d (_ BitVec 64))
(declare-const r (_ BitVec 64))
(declare-const b (_ BitVec 64))
(define-fun z () (_ BitVec 64) (_ bv0 64))
(define-fun t () (_ BitVec 64) (bvadd (bvadd r r) b))
(define-fun take () Bool (bvuge t d))
(define-fun next () (_ BitVec 64) (ite take (bvsub t d) t))
(assert (and (bvuge d (_ bv1 64)) (bvule d (_ bv65536 64)) (bvult r d) (bvule b (_ bv1 64))))
; No wrap on doubling/addition: widen before computing.
(push) (assert (distinct ((_ zero_extend 1) t) (bvadd (bvadd ((_ zero_extend 1) r) ((_ zero_extend 1) r)) ((_ zero_extend 1) b)))) (check-sat) (pop)
; t is less than 2*d and stays bounded by 131071.
(push) (assert (bvuge t (bvadd d d))) (check-sat) (pop)
(push) (assert (bvugt t (_ bv131071 64))) (check-sat) (pop)
; No subtraction underflow on the taken arm.
(push) (assert (and take (bvugt next t))) (check-sat) (pop)
; Next remainder satisfies the invariant.
(push) (assert (bvuge next d)) (check-sat) (pop)
; Local reconstruction, with no wrap in the sum.
(push) (assert (distinct ((_ zero_extend 1) t) (bvadd ((_ zero_extend 1) next) (ite take ((_ zero_extend 1) d) (_ bv0 65))))) (check-sat) (pop)
; Signed representability of intermediate and next remainder.
(push) (assert (or (bvslt t z) (bvslt next z))) (check-sat) (pop)
; Nonvacuity controls: both arms, top intermediate.
(push) (assert (and (= d (_ bv65536 64)) (= r (_ bv65535 64)) (= b (_ bv1 64)) (= next (_ bv65535 64)))) (check-sat) (pop)
(push) (assert (and (not take) (= d (_ bv65536 64)) (= r z) (= b (_ bv1 64)))) (check-sat) (pop)
; Mutation control: omit subtraction on the taken arm.
(push) (assert (and take (bvuge t d))) (check-sat) (pop)

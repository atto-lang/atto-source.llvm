; Fixed-width reference laws for checked-i32 overflow decisions.
; Does not prove LLVM intrinsic implementation, emitted CFG, or optimization.
(set-logic QF_BV)
(set-option :timeout 5000)
(declare-const x (_ BitVec 32))
(declare-const y (_ BitVec 32))
(define-fun sx ((a (_ BitVec 32))) (_ BitVec 33) ((_ sign_extend 1) a))
(define-fun addwide () (_ BitVec 33) (bvadd (sx x) (sx y)))
(define-fun subwide () (_ BitVec 33) (bvsub (sx x) (sx y)))
(define-fun negwide () (_ BitVec 33) (bvneg (sx x)))
(define-fun fits33 ((a (_ BitVec 33))) Bool (= a (sx ((_ extract 31 0) a))))
(define-fun sign ((a (_ BitVec 32))) (_ BitVec 1) ((_ extract 31 31) a))
(define-fun add32 () (_ BitVec 32) (bvadd x y))
(define-fun sub32 () (_ BitVec 32) (bvsub x y))
(define-fun addoverflow () Bool (and (= (sign x) (sign y)) (distinct (sign x) (sign add32))))
(define-fun suboverflow () Bool (and (distinct (sign x) (sign y)) (distinct (sign x) (sign sub32))))
; 1-3: independent sign-based decisions equal widened representability.
(push) (assert (distinct addoverflow (not (fits33 addwide)))) (check-sat) (pop)
(push) (assert (distinct suboverflow (not (fits33 subwide)))) (check-sat) (pop)
(push) (assert (distinct (= x #x80000000) (not (fits33 negwide)))) (check-sat) (pop)
; 4-6: when admitted, the actual low-width result sign extends to the wide result.
(push) (assert (not addoverflow)) (assert (distinct (sx add32) addwide)) (check-sat) (pop)
(push) (assert (not suboverflow)) (assert (distinct (sx sub32) subwide)) (check-sat) (pop)
(push) (assert (distinct x #x80000000)) (assert (distinct (sx (bvneg x)) negwide)) (check-sat) (pop)
; 7: signed 64-bit result fits i32 iff all high bits equal the low sign bit.
(declare-const w (_ BitVec 64))
(define-fun fits64 () Bool (= w ((_ sign_extend 32) ((_ extract 31 0) w))))
(define-fun inrange () Bool (and (bvsle #xffffffff80000000 w) (bvsle w #x000000007fffffff)))
(push) (assert (distinct fits64 inrange)) (check-sat) (pop)
; 8-10: counterexamples to plausible but incorrect rules.
(push) (assert (= x #x7fffffff)) (assert (= y #x00000001)) (assert addoverflow) (assert (not (bvult add32 x))) (check-sat) (pop)
(push) (assert (= x #x80000000)) (assert (= y #x00000001)) (assert suboverflow) (assert (not (bvult x y))) (check-sat) (pop)
(push) (assert (= x #x80000000)) (assert (= (bvneg x) x)) (assert (not (fits33 negwide))) (check-sat) (pop)

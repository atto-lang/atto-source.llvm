; Machine-width complement to continuation-capacity-inductive-v1.smt2.
; Abstract serialized counters, not concrete C++ slot or allocator refinement.
(set-logic QF_BV)
(declare-const cap (_ BitVec 64))
(declare-const free (_ BitVec 64))
(declare-const running (_ BitVec 64))
(define-fun zero () (_ BitVec 64) (_ bv0 64))
(define-fun one () (_ BitVec 64) (_ bv1 64))
(define-fun max () (_ BitVec 64) #xffffffffffffffff)
(define-fun inv ((f (_ BitVec 64)) (r (_ BitVec 64))) Bool
  (and (bvule r f) (bvule f cap)))
(define-fun wide ((x (_ BitVec 64))) (_ BitVec 65) ((_ zero_extend 1) x))
(define-fun occupancy ((f (_ BitVec 64)) (r (_ BitVec 64))) (_ BitVec 65)
  (bvadd (bvsub (wide cap) (wide f)) (wide r)))
(assert (distinct cap zero))
(push)
(assert (not (inv cap zero)))(check-sat)
(pop)
(assert (inv free running))
; Total is representable even at maximum capacity.
(push)
(assert (bvugt (occupancy free running) (wide cap)))(check-sat)
(pop)
; Guard matches strict capacity test without intermediate wrapping.
(push)
(assert (distinct (bvult running free) (bvult (occupancy free running) (wide cap))))(check-sat)
(pop)
; Register: subtraction is safe and preserves invariant.
(push)
(assert (bvult running free))
(assert (or (= free zero) (not (inv (bvsub free one) running))))(check-sat)
(pop)
; Claim: both increments are safe and occupancy is unchanged.
(push)
(assert (bvult free cap))
(assert (or (= free max) (= running max)
 (not (inv (bvadd free one) (bvadd running one)))
 (distinct (occupancy free running) (occupancy (bvadd free one) (bvadd running one)))))
(check-sat)
(pop)
; Pending cancellation increments free without wrap.
(push)
(assert (bvult free cap))
(assert (or (= free max) (not (inv (bvadd free one) running))))(check-sat)
(pop)
; Execution retirement decrements running without wrap.
(push)
(assert (bvugt running zero))
(assert (not (inv free (bvsub running one))))(check-sat)
(pop)
; Terminal clear preserves running loans and invariant.
(push)
(assert (not (inv cap running)))(check-sat)
(pop)
; Non-vacuity: maximum-capacity claim is admitted without wrap.
(push)
(assert (= cap max))(assert (= free (bvsub max one)))(assert (= running free))
(assert (bvult free cap))(assert (= (bvadd running one) max))(check-sat)
(pop)
; Mutation control: checking only free > 0 admits an over-capacity registration.
(push)
(assert (= cap one))(assert (= free one))(assert (= running one))
(assert (bvugt free zero))(assert (bvugt (occupancy (bvsub free one) running) (wide cap)))(check-sat)
(pop)
; Mutation control: an unguarded claim at full free-list wraps to zero.
(push)
(assert (= cap max))(assert (= free max))(assert (= running max))
(assert (= (bvadd free one) zero))(check-sat)
(pop)

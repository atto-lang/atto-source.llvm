; MODEL_ONLY: unsigned 64-bit length admission against a widened oracle.
; No claim about actual compiler rendering, UTF-8 validity, or allocation.
(set-logic QF_BV)
(declare-const cap (_ BitVec 64))
(declare-const used (_ BitVec 64))
(declare-const payload (_ BitVec 64))
(declare-const sep (_ BitVec 64))
(assert (bvule used cap))
(assert (bvule sep (_ bv1 64)))
(define-fun remaining () (_ BitVec 64) (bvsub cap used))
(define-fun admit () Bool
  (and (bvule sep remaining) (bvule payload (bvsub remaining sep))))
(define-fun total () (_ BitVec 66)
  (bvadd ((_ zero_extend 2) used)
         (bvadd ((_ zero_extend 2) sep) ((_ zero_extend 2) payload))))
(define-fun fits () Bool (bvule total ((_ zero_extend 2) cap)))
(define-fun narrow () (_ BitVec 64) (bvadd used (bvadd sep payload)))
; 1: guarded subtraction exactly agrees with mathematical capacity.
(push)(assert (distinct admit fits))(check-sat)(pop)
; 2: accepted append cannot wrap when computing the length.
(push)(assert admit)(assert (distinct ((_ zero_extend 2) narrow) total))(check-sat)(pop)
; 3: accepted append is monotone.
(push)(assert admit)(assert (bvult narrow used))(check-sat)(pop)
; 4: accepted append respects capacity.
(push)(assert admit)(assert (bvugt narrow cap))(check-sat)(pop)
; 5: omission of the separator guard allows unsigned subtraction underflow.
(push)(assert (bvule payload (bvsub remaining sep)))(assert (not fits))(check-sat)(pop)
; 6: wrapped addition compared to cap incorrectly admits an overflowing sum.
(push)(assert (bvule narrow cap))(assert (not fits))(check-sat)(pop)
; 7: ignoring separator debt admits a too-large record.
(push)(assert (bvule payload remaining))(assert (not fits))(check-sat)(pop)
; 8: exact full-capacity append is admissible (nonvacuity).
(push)(assert admit)(assert (= total ((_ zero_extend 2) cap)))(assert (= sep (_ bv1 64)))(check-sat)(pop)

; Abstract unsigned 64-bit debit and refund accounting; not runtime refinement.
(set-logic QF_BV)
(declare-const cap (_ BitVec 64))
(declare-const used (_ BitVec 64))
(declare-const debit (_ BitVec 64))
(declare-const refund (_ BitVec 64))
(define-fun wide ((x (_ BitVec 64))) (_ BitVec 65) ((_ zero_extend 1) x))
(define-fun sum () (_ BitVec 65) (bvadd (wide used) (wide debit)))
(define-fun guard () Bool (bvule debit (bvsub cap used)))
(assert (bvule used cap))
; Subtraction-based admission agrees with widened mathematical addition.
(push) (assert (distinct guard (bvule sum (wide cap)))) (check-sat) (pop)
; Accepted debit cannot wrap or exceed capacity.
(push) (assert guard) (assert (distinct sum (wide (bvadd used debit)))) (check-sat) (pop)
(push) (assert guard) (assert (bvugt (bvadd used debit) cap)) (check-sat) (pop)
; A recorded refund bounded by outstanding use cannot underflow.
(push) (assert (bvule refund used)) (assert (bvugt (bvsub used refund) used)) (check-sat) (pop)
; Adding then refunding the same accepted amount restores use.
(push) (assert guard) (assert (distinct (bvsub (bvadd used debit) debit) used)) (check-sat) (pop)
; Positive control: capacity and debit above the signed maximum are reachable.
(push) (assert (= cap #xffffffffffffffff)) (assert (= used #x0000000000000000)) (assert (= debit #x8000000000000000)) (assert guard) (check-sat) (pop)
; Wrong signed admission disagrees with unsigned accounting.
(push) (assert (distinct guard (bvsle debit (bvsub cap used)))) (check-sat) (pop)
; Testing a wrapped sum instead of a widened sum can admit an overflow.
(push) (assert (not guard)) (assert (bvule (bvadd used debit) cap)) (check-sat) (pop)

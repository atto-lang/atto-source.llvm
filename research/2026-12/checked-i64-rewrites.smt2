; Research model: checked signed i64, pure scalar observations only.
; SAT controls are intentional. Run: z3 -smt2 checked-i64-rewrites.smt2
(set-logic QF_BV)
(declare-const x (_ BitVec 64))
(define-fun wide ((v (_ BitVec 64))) (_ BitVec 66) ((_ sign_extend 2) v))
(define-fun fits ((v (_ BitVec 66))) Bool (= v (wide ((_ extract 63 0) v))))
(define-fun twice () (_ BitVec 66) (bvadd (wide x) (wide x)))
(define-fun twice64 () (_ BitVec 64) ((_ extract 63 0) twice))
(define-fun source-result () (_ BitVec 66) (bvadd (wide twice64) (wide twice64)))
(define-fun source-ok () Bool (and (fits twice) (fits source-result)))
(define-fun target-result () (_ BitVec 66) (bvshl (wide x) (_ bv2 66)))
(define-fun target-ok () Bool (fits target-result))
; Every i64 input: same success/overflow classification.
(push)
(assert (xor source-ok target-ok))
(check-sat)
(pop)
; Every successful input: same value.
(push)
(assert (and source-ok target-ok (distinct source-result target-result)))
(check-sat)
(pop)
; Negative control: (x + 1) * 0 cannot always fold to 0.
(push)
(assert (not (fits (bvadd (wide x) (_ bv1 66)))))
(check-sat)
(get-value (x))
(pop)
; Positive witness: successful arithmetic is not vacuous.
(push)
(assert (and source-ok (= x (_ bv10 64))))
(check-sat)
(pop)

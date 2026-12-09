; Abstract checked i64 addition and conditional assignment model, not emitted IR.
(set-logic QF_BV)
(declare-const x (_ BitVec 64))
(declare-const delta (_ BitVec 64))
(declare-const taken Bool)
(define-fun r () (_ BitVec 64) (bvadd x delta))
(define-fun wide () (_ BitVec 65) (bvadd ((_ sign_extend 1) x) ((_ sign_extend 1) delta)))
(define-fun overflow () Bool (distinct wide ((_ sign_extend 1) r)))
(define-fun sign-overflow () Bool (and (= ((_ extract 63 63) x) ((_ extract 63 63) delta)) (distinct ((_ extract 63 63) x) ((_ extract 63 63) r))))
(define-fun fault () Bool (and taken sign-overflow))
(define-fun commit () Bool (and taken (not fault)))
(define-fun out () (_ BitVec 64) (ite commit r x))
; Check native signed-add flag against independent widened result.
(push) (assert (distinct overflow sign-overflow)) (check-sat) (pop)
; Inactive arm neither faults nor modifies x, even for overflowing rhs.
(push) (assert (not taken)) (assert (or fault (distinct out x))) (check-sat) (pop)
; Selected nonfaulting write agrees with mathematical widened sum.
(push) (assert taken) (assert (not fault)) (assert (distinct ((_ sign_extend 1) out) wide)) (check-sat) (pop)
; Selected overflowing operation must fault without committing.
(push) (assert taken) (assert overflow) (assert (or (not fault) commit)) (check-sat) (pop)
; Controls: eager evaluation faults in inactive branch; unsigned overflow flag differs;
; unconditional wrapping store changes inactive branch.
(push) (assert (not taken)) (assert overflow) (check-sat) (pop)
(push) (assert (distinct overflow (bvult r x))) (check-sat) (pop)
(push) (assert (not taken)) (assert (distinct x r)) (check-sat) (pop)

; Abstract hosted Result first-fault contract, not compiler CFG refinement.
(set-logic QF_LIA)
(declare-const left Int)
(declare-const right Int)
(declare-const operation Int)
(declare-const payload Int)
(define-fun valid ((x Int)) Bool (or (= x 0) (= x 65537) (= x 65538)))
(assert (and (valid left) (valid right) (valid operation)))
(assert (and (<= (- 9223372036854775808) payload) (<= payload 9223372036854775807)))
(define-fun eval-right () Bool (= left 0))
(define-fun eval-op () Bool (and eval-right (= right 0)))
(define-fun error () Int (ite eval-op operation (ite eval-right right left)))
(define-fun tag () Int (ite (= error 0) 0 1))
(define-fun ok () Int (ite (= tag 0) payload 0))
; Left failure wins and skips both later stages.
(push) (assert (and (distinct left 0) (or eval-right eval-op (distinct error left)))) (check-sat) (pop)
; Right failure wins when left succeeded; no operation evaluation.
(push) (assert (and (= left 0) (distinct right 0) (or (not eval-right) eval-op (distinct error right)))) (check-sat) (pop)
; Operation error preserved after successful operands.
(push) (assert (and (= left 0) (= right 0) (distinct error operation))) (check-sat) (pop)
; Success exactly iff all three stages succeed.
(push) (assert (distinct (= tag 0) (and (= left 0) (= right 0) (= operation 0)))) (check-sat) (pop)
; Inactive payload fields are zero, successful payload is retained.
(push) (assert (or (and (= tag 1) (distinct ok 0)) (and (= tag 0) (or (distinct error 0) (distinct ok payload))))) (check-sat) (pop)
; Error identity remains one of the two canonical codes.
(push) (assert (and (= tag 1) (distinct error 65537) (distinct error 65538))) (check-sat) (pop)
; Mutants: prioritize right over left, eagerly evaluate operation, leak inactive payload.
(push) (assert (and (= left 65537) (= right 65538) (distinct right error))) (check-sat) (pop)
(push) (assert (and (distinct left 0) (not eval-op))) (check-sat) (pop)
(push) (assert (and (= tag 1) (distinct payload ok))) (check-sat) (pop)

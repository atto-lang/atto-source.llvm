; Full signed-i64 input domain, abstract add/sub and conditional selection.
; Run with z3 -smt2 checked_branch_i64.smt2. Expected: 4 unsat, 4 sat.
(set-logic QF_LIA)
(define-fun lo () Int (- 9223372036854775808))
(define-fun hi () Int 9223372036854775807)
(define-fun in64 ((x Int)) Bool (and (<= lo x) (<= x hi)))
(define-fun add_bad ((a Int) (b Int)) Bool
  (or (and (> b 0) (> a (- hi b))) (and (< b 0) (< a (- lo b)))))
(define-fun sub_bad ((a Int) (b Int)) Bool
  (or (and (> b 0) (< a (+ lo b))) (and (< b 0) (> a (+ hi b)))))
(define-fun exact ((sub Bool) (a Int) (b Int)) Int (ite sub (- a b) (+ a b)))
(define-fun bad ((sub Bool) (a Int) (b Int)) Bool (ite sub (sub_bad a b) (add_bad a b)))
(define-fun wrap ((x Int)) Int (+ lo (mod (- x lo) 18446744073709551616)))
(declare-const a Int)
(declare-const b Int)
(declare-const c Int)
(declare-const d Int)
(declare-const s Bool)
(declare-const t Bool)
(declare-const cond Bool)
(assert (and (in64 a) (in64 b) (in64 c) (in64 d)))
(define-fun chosen () Int (ite cond (exact s a b) (exact t c d)))
(define-fun trap () Bool (ite cond (bad s a b) (bad t c d)))
(define-fun result () Int (ite cond (wrap (exact s a b)) (wrap (exact t c d))))
; 1: add guard iff exact sum is outside the signed domain.
(push)
(assert (not (= (add_bad a b) (not (in64 (+ a b))))))
(check-sat)
(pop)
; 2: subtraction guard iff exact difference is outside the signed domain.
(push)
(assert (not (= (sub_bad a b) (not (in64 (- a b))))))
(check-sat)
(pop)
; 3: composed lazy branch guard iff selected mathematical result overflows.
(push)
(assert (not (= trap (not (in64 chosen)))))
(check-sat)
(pop)
; 4: no-trap wrapped machine result equals selected mathematical value.
(push)
(assert (and (not trap) (not (= result chosen))))
(check-sat)
(pop)
; 5: mutant eagerly traps on either arm, even when selected arm is valid.
(push)
(assert (and (not trap) (or (bad s a b) (bad t c d))))
(check-sat)
(pop)
; 6: mutant never traps, though selected arm may overflow.
(push)
(assert (not (in64 chosen)))
(check-sat)
(pop)
; 7: mutant selects other arm, both valid but distinct.
(push)
(assert (and (not (bad s a b)) (not (bad t c d)) (not (= (exact s a b) (exact t c d)))))
(check-sat)
(pop)
; 8: mutant changes strict positive overflow boundary to inclusive.
(push)
(assert (and (> b 0) (= a (- hi b)) (not (add_bad a b))))
(check-sat)
(pop)

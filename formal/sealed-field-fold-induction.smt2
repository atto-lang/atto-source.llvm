; Mathematical refinement of the count/valid fold in actor_sealed_field_reference.cpp.
; Unbounded list length; assumes each valid match is also a name match.
; Not a proof of C++ parsing, identity provenance, or production admission.
(set-logic QF_LIA)
(declare-const n Int)
(declare-const v Int)
(declare-const count Int)
(declare-const seen Bool)
(declare-const m Bool)
(declare-const good Bool)
(define-fun sat2 ((x Int)) Int (ite (>= x 2) 2 x))
(define-fun inv ((n Int) (v Int) (c Int) (s Bool)) Bool
  (and (>= n 0) (>= v 0) (<= v n) (= c (sat2 n)) (= s (> v 0))))
(define-fun nn () Int (+ n (ite m 1 0)))
(define-fun nv () Int (+ v (ite good 1 0)))
(define-fun nc () Int (ite m (sat2 (+ count 1)) count))
(define-fun ns () Bool (or seen good))
; Initial state, inductive step, final acceptance equivalence.
(push) (assert (not (inv 0 0 0 false))) (check-sat) (pop)
(push) (assert (and (inv n v count seen) (=> good m) (not (inv nn nv nc ns)))) (check-sat) (pop)
(push) (assert (and (inv n v count seen) (distinct (and (= count 1) seen) (and (= n 1) (= v 1))))) (check-sat) (pop)
; Nonmatching field cannot alter the fold.
(push) (assert (and (inv n v count seen) (=> good m) (not m) (or (distinct count nc) (distinct seen ns)))) (check-sat) (pop)
; Once two name matches exist, no further field can restore acceptance.
(push) (assert (and (inv n v count seen) (>= n 2) (=> good m) (and (= nc 1) ns))) (check-sat) (pop)
; One valid field followed by an invalid duplicate must reject.
(push) (assert (and (inv n v count seen) (= n 1) (= v 1) m (not good) (= nc 1) ns)) (check-sat) (pop)
; Negative controls: ignoring invalid duplicate, wrap-to-one, resetting valid flag on nonmatch.
(push) (assert (and (inv n v count seen) (= n 2) (= v 1) (= v 1) seen (not (= count 1)))) (check-sat) (pop)
(push) (assert (and (inv n v count seen) (= n 2) seen m (not good) (= (ite (= count 2) 1 (+ count 1)) 1))) (check-sat) (pop)
(push) (assert (and (inv n v count seen) (= n 1) (= v 1) (not m) (not good) ns (not good))) (check-sat) (pop)

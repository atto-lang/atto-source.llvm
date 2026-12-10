; Inductive arithmetic/control reference for the checked-ID synchronous churn slice.
; Each operation is abstract and atomic. A failed READY is fail-stop, not a graceful
; retirement claim. No runtime memory-model, implementation refinement or liveness proof.
(set-logic QF_LIA)
(declare-const lo Int)
(declare-const hi Int)
; phase: 0=head, 1=spawned, 2=ready, 3=joined, 4=fail-stop, 5=finished
(declare-const p Int)
(declare-const i Int)
(declare-const s Int)
(declare-const r Int)
(declare-const j Int)
(declare-const pp Int)
(declare-const ii Int)
(declare-const ss Int)
(declare-const rr Int)
(declare-const jj Int)
(define-fun bounds () Bool (and (<= 0 lo) (<= lo hi) (<= hi 1024)))
(define-fun inv ((p Int) (i Int) (s Int) (r Int) (j Int)) Bool
  (and (<= lo i) (<= i hi)
       (or (and (= p 0) (= s (- i lo)) (= r s) (= j s))
           (and (= p 1) (< i hi) (= s (+ (- i lo) 1)) (= r (- i lo)) (= j r))
           (and (= p 2) (< i hi) (= s (+ (- i lo) 1)) (= r s) (= j (- i lo)))
           (and (= p 3) (< i hi) (= s (+ (- i lo) 1)) (= r s) (= j s))
           (and (= p 4) (< i hi) (= s (+ (- i lo) 1)) (= r (- i lo)) (= j r))
           (and (= p 5) (= i hi) (= s (- i lo)) (= r s) (= j s)))))
(define-fun step () Bool
  (or (and (= p 0) (< i hi) (= pp 1) (= ii i) (= ss (+ s 1)) (= rr r) (= jj j))
      (and (= p 1) (= pp 2) (= ii i) (= ss s) (= rr (+ r 1)) (= jj j))
      (and (= p 1) (= pp 4) (= ii i) (= ss s) (= rr r) (= jj j))
      (and (= p 2) (= pp 3) (= ii i) (= ss s) (= rr r) (= jj (+ j 1)))
      (and (= p 3) (= pp 0) (= ii (+ i 1)) (= ss s) (= rr r) (= jj j))
      (and (= p 0) (= i hi) (= pp 5) (= ii i) (= ss s) (= rr r) (= jj j))))
(assert bounds)
; 1. Initialization.
(push) (assert (not (inv 0 lo 0 0 0))) (check-sat) (pop)
; 2. Inductive preservation for all legal steps.
(push) (assert (inv p i s r j)) (assert step) (assert (not (inv pp ii ss rr jj))) (check-sat) (pop)
; 3. Successful termination counts match the exact trip count.
(push) (assert (inv p i s r j)) (assert (= p 5)) (assert (or (distinct i hi) (distinct s (- hi lo)) (distinct r s) (distinct j s))) (check-sat) (pop)
; 4. At most one spawned-not-joined actor; joins never precede readiness.
(push) (assert (inv p i s r j)) (assert (or (< j 0) (> j r) (> r s) (> (- s j) 1))) (check-sat) (pop)
; 5. No signed overflow in the increment on the actual joined edge.
(push) (assert (inv p i s r j)) (assert (= p 3)) (assert (or (> (+ i 1) 9223372036854775807) (> (+ i 1) hi))) (check-sat) (pop)
; 6. Failed readiness cannot enter another iteration or complete.
(push) (assert (inv p i s r j)) (assert (= p 4)) (assert step) (check-sat) (pop)
; 7-9. Nonvacuity: start, normal return, and failure are admitted.
(push) (assert (= lo 0)) (assert (= hi 1)) (assert (inv p i s r j)) (assert (= p 0)) (assert step) (assert (= pp 1)) (check-sat) (pop)
(push) (assert (= lo 0)) (assert (= hi 1)) (assert (inv 5 1 1 1 1)) (check-sat) (pop)
(push) (assert (= lo 0)) (assert (= hi 1)) (assert (inv 4 0 1 0 0)) (check-sat) (pop)
; 10-12. Mutations: skip READY, skip physical join, count denied READY.
(push) (assert (inv 1 i s r j)) (assert (not (inv 3 i s r (+ j 1)))) (check-sat) (pop)
(push) (assert (inv 2 i s r j)) (assert (not (inv 0 (+ i 1) s r j))) (check-sat) (pop)
(push) (assert (inv 4 i s r j)) (assert (not (inv 0 (+ i 1) s r j))) (check-sat) (pop)

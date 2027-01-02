; Abstract serialized closed-admission protocol. Pending includes in-flight.
; A progress step is a returned callback or retirement of an empty slot.
; Does not establish lock acquisition fairness or termination of callbacks.
(set-logic QF_LIA)
(declare-const closed Bool)
(declare-const closed2 Bool)
(declare-const occupied Int)
(declare-const pending Int)
(declare-const flight Int)
(declare-const o2 Int)
(declare-const p2 Int)
(declare-const f2 Int)
(declare-const op Int) ; 0 close, 1 claim, 2 commit nonfinal, 3 commit final, 4 retire empty, 5 cancel, 6 admit
(declare-const fresh Int)
(define-fun inv ((o Int) (p Int) (f Int)) Bool (and (>= o 0) (>= p 0) (>= f 0) (<= f o) (<= f p) (=> (= o 0) (= p 0))))
(assert (inv occupied pending flight))
(define-fun same () Bool (and (= o2 occupied) (= p2 pending) (= f2 flight)))
(define-fun step () Bool (or
 (and (= op 0) closed2 same)
 (and (= op 1) (> occupied flight) (> pending flight) (= closed2 closed) (= o2 occupied) (= p2 pending) (= f2 (+ flight 1)))
 (and (= op 2) (> flight 0) (> pending 1) (= closed2 closed) (= o2 occupied) (= p2 (- pending 1)) (= f2 (- flight 1)))
 (and (= op 3) (> flight 0) (=> (= occupied 1) (= pending 1)) (= closed2 closed) (= o2 (- occupied 1)) (= p2 (- pending 1)) (= f2 (- flight 1)))
 (and (= op 4) (> occupied flight) (=> (= occupied 1) (= pending 0)) (= closed2 closed) (= o2 (- occupied 1)) (= p2 pending) (= f2 flight))
 (and (= op 5) (= closed2 closed) same)
 (and (= op 6) (not closed) (>= fresh 0) (= closed2 closed) (= o2 (+ occupied 1)) (= p2 (+ pending fresh)) (= f2 flight))))
; Closure is irreversible.
(push)
(assert (and closed step (not closed2)))
(check-sat)
(pop)
; No admission after close.
(push)
(assert (and closed step (= op 6)))
(check-sat)
(pop)
; All abstract transitions preserve count validity.
(push)
(assert (and step (not (inv o2 p2 f2))))
(check-sat)
(pop)
; After close, claim or cancellation does not increase outstanding potential.
(push)
(assert (and closed step (> (+ o2 p2) (+ occupied pending))))
(check-sat)
(pop)
; Each completed callback or empty retirement strictly decreases potential.
(push)
(assert (and closed step (or (= op 2) (= op 3) (= op 4)) (>= (+ o2 p2) (+ occupied pending))))
(check-sat)
(pop)
; An empty closed registry has neither stored nor in-flight obligations.
(push)
(assert (and closed (= occupied 0) (or (> pending 0) (> flight 0))))
(check-sat)
(pop)
; Closing during an in-flight callback is possible without removing ownership.
(push)
(assert (and (not closed) (> flight 0) step (= op 0) closed2 (= f2 flight)))
(check-sat)
(pop)
; Omitting the close guard permits admission after close.
(push)
(assert (and closed (= o2 (+ occupied 1)) (= p2 (+ pending 1)) (= f2 flight)))
(check-sat)
(pop)
; Conditional round-robin fairness: a continuously eligible target is at
; cyclic distance d from the cursor. A successful selection at offset k
; cannot skip the eligible target. If another slot is chosen, k < d and
; the next cursor reduces its distance to d-k-1. No mutex fairness claim.
(declare-const slots Int)
(declare-const distance Int)
(declare-const offset Int)
(assert (and (> slots 0) (<= 0 distance) (< distance slots) (<= 0 offset) (<= offset distance)))
(push)
(assert (< offset distance))
(assert (or (< (- distance offset 1) 0) (>= (- distance offset 1) distance)))
(check-sat)
(pop)
(push)
(assert (= distance 0))
(assert (distinct offset distance))
(check-sat)
(pop)

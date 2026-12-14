; Reference committed-edge cadence; dispatch breaks contribute zero edges.
; Not a wall-clock, scheduler progress, or suspension-legality proof.
(set-logic QF_LIA)
(declare-const phase Int)
(declare-const a Int)
(declare-const b Int)
(declare-const k Int)
(assert (and (<= 0 phase) (< phase 128) (<= 0 a) (<= 0 b)))
(define-fun distance () Int (- 128 phase))
(define-fun after-a () Int (mod (+ phase a) 128))
(define-fun after-b () Int (mod (+ after-a b) 128))
(define-fun polls-a () Int (div (+ phase a) 128))
(define-fun polls-b () Int (div (+ after-a b) 128))
; Every phase has a next ticket within 1..128 completed edges.
(push)(assert (or (< distance 1) (> distance 128)))(check-sat)(pop)
; No earlier positive completed edge can yield a ticket.
(push)(assert (and (> k 0) (< k distance) (= (mod (+ phase k) 128) 0)))(check-sat)(pop)
; The computed next ticket is exact.
(push)(assert (distinct (mod (+ phase distance) 128) 0))(check-sat)(pop)
; Splitting the same edges across dispatches preserves phase.
(push)(assert (distinct after-b (mod (+ phase a b) 128)))(check-sat)(pop)
; Splitting preserves the number of issued tickets (not consumed checks).
(push)(assert (distinct (+ polls-a polls-b) (div (+ phase a b) 128)))(check-sat)(pop)
; Any 128 consecutive committed edges issue exactly one ticket.
(push)(assert (distinct (div (+ phase 128) 128) 1))(check-sat)(pop)
; Positive control: a split immediately before wrap still issues a ticket.
(push)(assert (and (= phase 0) (= a 127) (= b 1) (= after-b 0) (= (+ polls-a polls-b) 1)))(check-sat)(pop)
; Mutation: resetting phase on dispatch loses a ticket at that split.
(push)(assert (and (= phase 0) (= a 127) (= b 1) (> (+ polls-a polls-b) (+ polls-a (div b 128)))))(check-sat)(pop)
; Mutation: using a 64-edge period issues a spurious early ticket.
(push)(assert (and (= phase 0) (= k 64) (< k distance) (= (mod (+ phase k) 64) 0)))(check-sat)(pop)

; Inductive integer abstraction of NativeSelectContinuationFence counters.
; Forge header blob bcebf672c7c7c1bdc2a9dff5b96b51179c7f0ec5.
; Assumes mutex serialization, distinct active slots, and one retirement per loan.
; No proof of slot identity, memory ordering, allocation, or C++ refinement.
(set-logic QF_LIA)
(declare-const capacity Int)
(declare-const free Int)
(declare-const running Int)
(declare-const nextFree Int)
(declare-const nextRunning Int)
(declare-const op Int)
(define-fun maxSize () Int 18446744073709551615)
(define-fun invariant ((f Int) (r Int)) Bool
  (and (<= 0 r) (<= r f) (<= f capacity)))
(assert (and (<= 1 capacity) (<= capacity maxSize)))
; 0 register, 1 claim, 2 pending cancel, 3 execution retirement,
; 4 terminal clear, 5 generation advance, 6 rejected/no-op.
(define-fun transition () Bool (or
  (and (= op 0) (< running free) (= nextFree (- free 1)) (= nextRunning running))
  (and (= op 1) (< free capacity) (= nextFree (+ free 1)) (= nextRunning (+ running 1)))
  (and (= op 2) (< free capacity) (= nextFree (+ free 1)) (= nextRunning running))
  (and (= op 3) (> running 0) (= nextFree free) (= nextRunning (- running 1)))
  (and (= op 4) (= nextFree capacity) (= nextRunning running))
  (and (= op 5) (= running 0) (= nextFree capacity) (= nextRunning 0))
  (and (= op 6) (= nextFree free) (= nextRunning running))))
; Initial state establishes invariant.
(push)
(assert (not (invariant capacity 0)))(check-sat)
(pop)
(assert (invariant free running))
; Inductive step for every transition.
(push)
(assert transition)(assert (not (invariant nextFree nextRunning)))(check-sat)
(pop)
; Total outstanding work cannot exceed capacity.
(push)
(assert (> (+ (- capacity free) running) capacity))(check-sat)
(pop)
; Subtraction-based admission is exactly the strict room test.
(push)
(assert (distinct (< running free) (< (+ (- capacity free) running) capacity)))(check-sat)
(pop)
; Accepted registration cannot underflow the free-list index.
(push)
(assert (< running free))(assert (< (- free 1) 0))(check-sat)
(pop)
; Claim preserves total pending plus running.
(push)
(assert transition)(assert (= op 1))
(assert (distinct (+ (- capacity free) running) (+ (- capacity nextFree) nextRunning)))(check-sat)
(pop)
; All represented post-state counters fit unsigned 64 bits.
(push)
(assert transition)(assert (or (> nextFree maxSize) (> nextRunning maxSize)))(check-sat)
(pop)
; Nonvacuity: claim at full occupancy is permitted.
(push)
(assert (= capacity 2))(assert (= free 1))(assert (= running 1))
(assert transition)(assert (= op 1))(assert (= nextRunning 2))(check-sat)
(pop)
; Nonvacuity: terminal clear keeps an execution loan alive.
(push)
(assert (= capacity 2))(assert (= free 1))(assert (= running 1))
(assert transition)(assert (= op 4))(assert (= nextRunning 1))(check-sat)
(pop)
; Nonvacuity: available capacity permits registration.
(push)
(assert (= capacity 2))(assert (= free 2))(assert (= running 1))
(assert transition)(assert (= op 0))(assert (= nextFree 1))(check-sat)
(pop)

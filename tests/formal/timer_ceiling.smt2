; Model of the due-list branch of ores_timer_wheel_next_deadline_ns.
; Source: NativeTimerWheelImpl.inc, blob 0465c2811cd96f76c4f4bcb026601da0d3c6a2cb.
; Run: z3 -smt2 timer_ceiling.smt2
; Expected: five unsat results, then sat (old implementation negative control).
; Scope: all unsigned 64-bit clock values, assuming a nonempty due list.
; Does not prove list maintenance, concurrency, or compiler/guest execution.
(set-logic QF_BV)
(define-fun sentinel () (_ BitVec 64) #xffffffffffffffff)
(define-fun next-due ((now (_ BitVec 64))) (_ BitVec 64)
  (ite (= now sentinel) (bvsub sentinel #x0000000000000001) now))
(define-fun old-next-due ((now (_ BitVec 64))) (_ BitVec 64) now)
(declare-const now (_ BitVec 64))
(declare-const later (_ BitVec 64))
(declare-const bound (_ BitVec 64))
; Due work never advertises an empty wheel.
(push)
(assert (= (next-due now) sentinel))
(check-sat)
(pop)
; The advertised deadline is not in the future.
(push)
(assert (bvugt (next-due now) now))
(check-sat)
(pop)
; All non-ceiling timestamps are unchanged.
(push)
(assert (distinct now sentinel))
(assert (distinct (next-due now) now))
(check-sat)
(pop)
; The clamp is the greatest non-sentinel timestamp not after now.
(push)
(assert (distinct bound sentinel))
(assert (bvule bound now))
(assert (bvugt bound (next-due now)))
(check-sat)
(pop)
; The due deadline remains monotonic as time advances.
(push)
(assert (bvule now later))
(assert (bvugt (next-due now) (next-due later)))
(check-sat)
(pop)
; Negative control: the old implementation aliases the empty sentinel.
(push)
(assert (= (old-next-due now) sentinel))
(check-sat)
(pop)

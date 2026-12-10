; Abstract linearized task transitions. Not a proof of an atomic implementation.
; phase 0=active, 1=suspended, 2=completed, 3=cancelled.
; action 0=suspend, 1=resume, 2=complete, 3=cancel, 4=recycle.
; Epochs are mathematical positive integers; recycling never wraps.
(set-logic QF_LIA)
(declare-const g Int)
(declare-const p Int)
(declare-const d Int)
(declare-const pub Bool)
(declare-const token Int)
(declare-const act Int)
(define-fun terminal ((p Int)) Bool (>= p 2))
(define-fun inv ((g Int) (p Int) (d Int) (pub Bool)) Bool
  (and (> g 0) (<= 0 p) (<= p 3)
       (= d (ite (terminal p) 1 0)) (= pub (= p 2))))
(define-fun recycle ((g Int) (p Int) (t Int) (a Int)) Bool
  (and (= g t) (terminal p) (= a 4)))
(define-fun phase ((g Int) (p Int) (t Int) (a Int)) Int
  (ite (not (= g t)) p
    (ite (recycle g p t a) 0
      (ite (terminal p) p
        (ite (and (= p 0) (= a 0)) 1
          (ite (and (= p 1) (= a 1)) 0
            (ite (and (= p 0) (= a 2)) 2 (ite (= a 3) 3 p))))))))
(define-fun np () Int (phase g p token act))
(define-fun ng () Int (ite (recycle g p token act) (+ g 1) g))
; Count actual release and publication events, rather than resetting on every action.
(define-fun release () Int (ite (and (not (terminal p)) (terminal np)) 1 0))
(define-fun publish () Bool (and (not (terminal p)) (= np 2)))
(define-fun nd () Int (ite (recycle g p token act) 0 (+ d release)))
(define-fun npu () Bool (and (not (recycle g p token act)) (or pub publish)))
; 1 initial invariant.
(push)
(assert (not (inv 1 0 0 false)))
(check-sat)
(pop)
(assert (inv g p d pub))
; 2 inductive preservation.
(push)
(assert (not (inv ng np nd npu)))
(check-sat)
(pop)
; 3 stale handles cannot change state or emit an event.
(push)
(assert (not (= token g)))
(assert (or (not (= ng g)) (not (= np p)) (not (= nd d)) (not (= npu pub)) (not (= release 0)) publish))
(check-sat)
(pop)
; 4 terminal actions other than authorized recycle have no effect.
(push)
(assert (terminal p))
(assert (not (recycle g p token act)))
(assert (or (not (= ng g)) (not (= np p)) (not (= nd d)) (not (= npu pub)) (not (= release 0)) publish))
(check-sat)
(pop)
; 5 resume retains resource and never publishes.
(push)
(assert (and (= token g) (= p 1) (= act 1)))
(assert (or (not (= np 0)) (not (= nd 0)) publish))
(check-sat)
(pop)
; 6 cancellation of active/suspended task releases exactly once.
(push)
(assert (and (= token g) (not (terminal p)) (= act 3)))
(assert (or (not (= np 3)) (not (= release 1)) (not (= nd 1)) npu))
(check-sat)
(pop)
; 7/8 both linearizations of simultaneous completion/cancellation: first wins.
(push)
(assert (= p 0))
(assert (not (= (phase g (phase g p g 2) g 3) 2)))
(check-sat)
(pop)
(push)
(assert (= p 0))
(assert (not (= (phase g (phase g p g 3) g 2) 3)))
(check-sat)
(pop)
; 9 recycle increments epoch and old token cannot affect new task.
(push)
(assert (recycle g p token act))
(assert (or (not (= ng (+ g 1))) (not (= np 0)) (not (= nd 0)) npu
            (not (= (phase ng np g 3) 0)) (not (= (phase ng np g 2) 0))))
(check-sat)
(pop)
; 10 no terminal publication unless completed by authorized active action.
(push)
(assert publish)
(assert (not (and (= token g) (= p 0) (= act 2))))
(check-sat)
(pop)
; Witnesses for defective alternatives.
; 11 generation-blind cancellation of a reused task.
(push)
(assert (and (= p 0) (not (= token g)) (= act 3)))
(assert (not (= np (phase g p g act))))
(check-sat)
(pop)
; 12 non-absorbing terminal state double releases on duplicate cancel.
(push)
(assert (and (= p 3) (= token g) (= act 3)))
(assert (not (inv ng np (+ d 1) npu)))
(check-sat)
(pop)
; 13 completing while suspended is an invalid early publication.
(push)
(assert (and (= p 1) (= token g) (= act 2)))
(assert (not (= np 2)))
(check-sat)
(pop)
; 14 recycling without epoch increment enables old cancellation.
(push)
(assert (recycle g p token act))
(assert (not (= (phase g np g 3) (phase ng np g 3))))
(check-sat)
(pop)

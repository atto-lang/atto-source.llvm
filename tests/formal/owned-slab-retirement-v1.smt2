; MODEL_ONLY: atomic single-scheduler session, successful initialized heap.
; Retirement is an abstract effect; no C++ memory-model or scrub refinement.
(set-logic QF_LIA)
(declare-const cap Int)
(declare-const pins Int)
(declare-const phase Int)
(declare-const clean Bool)
(define-fun inv ((p Int) (s Int) (c Bool)) Bool
 (and (> cap 0) (<= 0 p cap) (<= 0 s 2)
      (=> (= s 1) (> p 0)) (=> (= s 2) (= p 0)) (= c (= s 2))))
(assert (inv pins phase clean))
; Successful pin.
(push)
(assert (and (= phase 0) (< pins cap)))
(assert (not (inv (+ pins 1) phase clean)))
(check-sat)
(pop)
; Close finalizes only if no pins remain.
(push)
(assert (= phase 0))
(assert (not (inv pins (ite (= pins 0) 2 1) (= pins 0))))
(check-sat)
(pop)
; Drop a unique live pin; last pin finalizes a closing session.
(push)
(assert (and (< phase 2) (> pins 0)))
(define-fun final () Bool (and (= phase 1) (= pins 1)))
(assert (not (inv (- pins 1) (ite final 2 phase) final)))
(check-sat)
(pop)
; Closed/recycled region cannot have any live pin.
(push)
(assert (= phase 2))
(assert (> pins 0))
(check-sat)
(pop)
; Negative control: immediate close despite live pins.
(push)
(assert (and (= phase 0) (> pins 0)))
(assert (not (inv pins 2 true)))
(check-sat)
(pop)
; Negative control: omit retirement when dropping last pin.
(push)
(assert (and (= phase 1) (= pins 1)))
(assert (not (inv 0 1 false)))
(check-sat)
(pop)

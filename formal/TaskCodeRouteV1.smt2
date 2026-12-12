; MODEL_ONLY: one serialized actor, route leases abstracted as generation IDs.
; DATA adoption and frame creation are one atomic logical operation. Real
; scheduler retention, pointer lifetimes and C memory ordering are assumptions.
(set-logic QF_LIA)
(declare-const live Bool)
(declare-const stopped Bool)
(declare-const parked Bool)
(declare-const adopted Int)
(declare-const published Int)
(declare-const frame Int)
(declare-const expected Int)
(declare-const wake Int)
(declare-const op Int)
(define-fun limit () Int 18446744073709551614)
(define-fun inv ((l Bool) (s Bool) (p Bool) (a Int) (r Int) (f Int)) Bool
  (and (<= 1 a) (<= a r) (<= r limit)
       (=> p (and l (= f a)))
       (=> (not p) (= f 0))
       (=> (not l) (and s (not p)))))
; publish, admit DATA, wake settle, stop request, cleanup, finalize, no-op
(define-fun pub () Bool (and (= op 0) live (not stopped) (= expected published) (< published limit)))
(define-fun admit () Bool (and (= op 1) live (not stopped) (not parked)))
(define-fun resume () Bool (and (= op 2) live (not stopped) parked (= wake frame)))
(define-fun stop () Bool (and (= op 3) live))
(define-fun cleanup () Bool (and (= op 4) live stopped parked))
(define-fun finalize () Bool (and (= op 5) live stopped (not parked)))
(define-fun l1 () Bool (and live (not finalize)))
(define-fun s1 () Bool (or stopped stop))
(define-fun p1 () Bool (or admit (and parked (not (or resume cleanup)))))
(define-fun a1 () Int (ite admit published adopted))
(define-fun r1 () Int (ite pub (+ published 1) published))
(define-fun f1 () Int (ite admit published (ite (or resume cleanup) 0 frame)))
; Lease release on adoption (old adopted), supersession (old pending), or
; finalization (adopted and any pending). No image IDs are reused.
(define-fun release-adopted () Bool (or (and admit (< adopted published)) finalize))
(define-fun release-pending () Bool (and pub (< adopted published)))
(assert (inv live stopped parked adopted published frame))
(assert (and (<= 0 op) (<= op 6)))
; 1 initialization
(push) (assert (not (inv true false false 1 1 0))) (check-sat) (pop)
; 2 induction
(push) (assert (not (inv l1 s1 p1 a1 r1 f1))) (check-sat) (pop)
; 3 publish while parked leaves captured code unchanged
(push) (assert pub) (assert parked) (assert (or (distinct a1 adopted) (distinct f1 frame) (not p1))) (check-sat) (pop)
; 4 no adopted lease release while a frame remains live
(push) (assert parked) (assert release-adopted) (check-sat) (pop)
; 5 superseding pending generation cannot release the frame image
(push) (assert parked) (assert release-pending) (assert (= published frame)) (check-sat) (pop)
; 6 stale generation wake cannot settle the frame
(push) (assert (distinct wake frame)) (assert resume) (check-sat) (pop)
; 7 publication CAS and no-wrap
(push) (assert pub) (assert (or (distinct expected published) (<= r1 published) (> r1 limit))) (check-sat) (pop)
; 8 STOP request alone leaves the frame and pin intact
(push) (assert stop) (assert parked) (assert (or (not p1) (distinct f1 frame) release-adopted)) (check-sat) (pop)
; 9 finalization requires physical cleanup (abstracted as no parked frame)
(push) (assert finalize) (assert parked) (check-sat) (pop)
; 10 next admitted DATA adopts newest published route, not stale pending
(push) (assert admit) (assert (or (distinct f1 published) (distinct a1 published))) (check-sat) (pop)
; counterexamples: adopting while parked, release on stop request, stale wake
(push) (assert parked) (assert (< adopted published)) (assert (not (inv live stopped parked published published frame))) (check-sat) (pop)
(push) (assert stop) (assert parked) (assert (= frame adopted)) (check-sat) (pop)
(push) (assert parked) (assert live) (assert (not stopped)) (assert (= op 2)) (assert (distinct wake frame)) (check-sat) (pop)

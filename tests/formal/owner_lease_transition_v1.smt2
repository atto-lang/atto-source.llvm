; Abstract single-owner transition relation. Owner methods linearize under its
; mutex; this model does NOT prove that the C++ implementation refines it.
(set-logic QF_LIA)
(declare-const r Int)
(declare-const w Bool)
(declare-const g Int)
(declare-const n Int)
(declare-const cap Int)
(declare-const closed Bool)
(declare-const op Int)
(define-fun max () Int 18446744073709551615)
(define-fun inv ((rr Int) (ww Bool) (gg Int) (nn Int)) Bool
 (and (<= 0 rr) (<= rr max) (=> ww (= rr 0)) (<= 1 gg) (<= gg max)
      (<= 0 nn) (<= nn cap) (<= 1 cap)))
(define-fun live () Bool (or w (> r 0)))
; 0 read, 1 write, 2 release-read, 3 release-write, 4 append, 5 close.
(define-fun ok () Bool
 (or (and (= op 0) (not closed) (not w) (< r max))
     (and (= op 1) (not closed) (not live))
     (and (= op 2) (> r 0))
     (and (= op 3) w)
     (and (= op 4) (not closed) (not live) (< n cap) (< g max))
     (= op 5)))
(define-fun r2 () Int (ite (and ok (= op 0)) (+ r 1) (ite (and ok (= op 2)) (- r 1) r)))
(define-fun w2 () Bool (ite (and ok (= op 1)) true (ite (and ok (= op 3)) false w)))
(define-fun g2 () Int (ite (and ok (= op 4)) (+ g 1) g))
(define-fun n2 () Int (ite (and ok (= op 4)) (+ n 1) n))
(define-fun c2 () Bool (or closed (and ok (= op 5))))
(assert (inv r w g n))
(assert (<= 0 op))(assert (<= op 5))
; Inductive safety, frame conditions and monotonicity.
(push)(assert (not (inv r2 w2 g2 n2)))(check-sat)(pop)
(push)(assert live)(assert (not (= g g2)))(check-sat)(pop)
(push)(assert closed)(assert (or (= op 0) (= op 1) (= op 4)))(assert ok)(check-sat)(pop)
(push)(assert (not ok))(assert (or (not (= r r2)) (not (= w w2)) (not (= g g2)) (not (= n n2)) (not (= closed c2))))(check-sat)(pop)
(push)(assert (and ok (= op 5)))(assert (or (not (= r r2)) (not (= w w2)) (not (= g g2)) (not (= n n2))))(check-sat)(pop)
(push)(assert (or (< g2 g) (< n2 n) (and closed (not c2))))(check-sat)(pop)
(push)(assert (and ok (= op 4)))(assert (or (not (= g2 (+ g 1))) (not (= n2 (+ n 1))) live))(check-sat)(pop)
; Defective transitions: allow read beside writer; append while pinned;
; drop a live pin on close; increment a maximal generation.
(push)(assert (= op 0))(assert w)(assert (not (inv (+ r 1) w g n)))(check-sat)(pop)
(push)(assert (= op 4))(assert live)(assert (< g max))(assert (< n cap))(assert (not (= (+ g 1) g)))(check-sat)(pop)
(push)(assert (= op 5))(assert (> r 0))(assert (not (= 0 r)))(check-sat)(pop)
(push)(assert (= op 4))(assert (= g max))(assert (< n cap))(assert (not (inv r w (+ g 1) (+ n 1))))(check-sat)(pop)

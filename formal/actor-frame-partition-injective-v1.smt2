; Historical LLVM #722 scalar-frame layout, not a proof of current compiler refinement.
(set-logic QF_LIA)
(declare-const d Int)
(declare-const c Int)
(declare-const e Int)
(declare-const f Int)
(define-fun valid ((depth Int) (cell Int)) Bool
  (and (<= 0 depth) (< depth 64) (<= 0 cell) (< cell 48)))
(define-fun addr ((depth Int) (cell Int)) Int (+ 32 (* depth 48) cell))
; Distinct valid coordinates cannot alias.
(push)
(assert (and (valid d c) (valid e f) (or (not (= d e)) (not (= c f))) (= (addr d c) (addr e f))))
(check-sat)
(pop)
; Every valid cell is inside the VM partition [32,3104).
(push)
(assert (and (valid d c) (or (< (addr d c) 32) (>= (addr d c) 3104))))
(check-sat)
(pop)
; Last occupied byte (8-byte words) is below the 64 KiB arena.
(push)
(assert (and (valid d c) (>= (+ (* 8 (addr d c)) 7) 65536)))
(check-sat)
(pop)
; Adjacent frames cannot overlap, even at their extreme cells.
(push)
(assert (and (valid d c) (valid e f) (< d e) (>= (addr d c) (addr e f))))
(check-sat)
(pop)
; Positive control at the final legal coordinate.
(push)
(assert (and (valid d c) (= d 63) (= c 47) (= (addr d c) 3103)))
(check-sat)
(pop)
; Defective stride 47 admits an alias across adjacent frames.
(push)
(assert (and (valid d c) (valid e f) (< d e) (= (+ 32 (* d 47) c) (+ 32 (* e 47) f))))
(check-sat)
(pop)
; Defective upper cell bound admits the next frame's first word.
(push)
(assert (and (<= 0 d) (< d 63) (= c 48) (= e (+ d 1)) (= f 0) (valid e f) (= (addr d c) (addr e f))))
(check-sat)
(pop)

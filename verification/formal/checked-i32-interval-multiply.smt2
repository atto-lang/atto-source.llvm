; Independent mathematical abstraction of CheckedI32Source.hpp endpoint multiplication.
; Real arithmetic is stronger than the integer endpoint domain; no compiler refinement claim.
(set-logic QF_NRA)
(set-option :timeout 10000)
(define-fun i32 ((x Real)) Bool (and (<= (- 2147483648) x) (<= x 2147483647)))
(define-fun i64 ((x Real)) Bool (and (<= (- 9223372036854775808) x) (<= x 9223372036854775807)))
(define-fun inside ((l Real) (h Real) (v Real)) Bool (and (<= l v) (<= v h)))
(define-fun mn ((a Real) (b Real)) Real (ite (<= a b) a b))
(define-fun mx ((a Real) (b Real)) Real (ite (>= a b) a b))
(declare-const al Real)
(declare-const ah Real)
(declare-const bl Real)
(declare-const bh Real)
(declare-const x Real)
(declare-const y Real)
(assert (and (i32 al) (i32 ah) (i32 bl) (i32 bh) (inside al ah x) (inside bl bh y)))
(define-fun p00 () Real (* al bl))
(define-fun p01 () Real (* al bh))
(define-fun p10 () Real (* ah bl))
(define-fun p11 () Real (* ah bh))
(define-fun lo () Real (mn (mn p00 p01) (mn p10 p11)))
(define-fun hi () Real (mx (mx p00 p01) (mx p10 p11)))
; Containment by concrete operand sign quadrant.
(push) (assert (and (>= x 0) (>= y 0))) (assert (not (inside lo hi (* x y)))) (check-sat) (pop)
(push) (assert (and (>= x 0) (<= y 0))) (assert (not (inside lo hi (* x y)))) (check-sat) (pop)
(push) (assert (and (<= x 0) (>= y 0))) (assert (not (inside lo hi (* x y)))) (check-sat) (pop)
(push) (assert (and (<= x 0) (<= y 0))) (assert (not (inside lo hi (* x y)))) (check-sat) (pop)
; All four endpoint products fit signed i64, and accepted endpoints imply i32 result.
(push) (assert (not (and (i64 p00) (i64 p01) (i64 p10) (i64 p11)))) (check-sat) (pop)
(push) (assert (and (i32 lo) (i32 hi))) (assert (not (i32 (* x y)))) (check-sat) (pop)
; Unary minus is modeled as checked 0 - operand.
(push) (assert (not (inside (- ah) (- al) (- x)))) (check-sat) (pop)
(push) (assert (and (i32 (- ah)) (i32 (- al)))) (assert (not (i32 (- x)))) (check-sat) (pop)
; Mutation controls: omit mixed-sign corner, use wrong sign extrema, drop min-int guard.
(push) (assert (= al (- 2))) (assert (= ah 1)) (assert (= bl (- 1))) (assert (= bh 3)) (assert (= x al)) (assert (= y bh)) (assert (< (* x y) (mn p00 (mn p10 p11)))) (check-sat) (pop)
(push) (assert (= al (- 2))) (assert (= ah (- 1))) (assert (= x al)) (assert (not (inside al ah (- x)))) (check-sat) (pop)
(push) (assert (= al (- 2147483648))) (assert (= ah al)) (assert (not (i32 (- x)))) (check-sat) (pop)
; Boundary: MIN * MIN is safe in i64, not i32.
(push) (assert (= x (- 2147483648))) (assert (= y x)) (assert (and (i64 (* x y)) (not (i32 (* x y))))) (check-sat) (pop)

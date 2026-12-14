; IndexLoanLayoutV1 geometry, normalized affine row addresses.
; Mathematical integers. The layout caller establishes same allocation, stride,
; provenance and live identity. No compiler MIR or concurrent runtime claim.
(set-logic QF_LIA)
(declare-const n Int)
(declare-const s Int)
(declare-const o Int)
(declare-const w Int)
(declare-const p Int)
(declare-const q Int)
(declare-const lo Int)
(declare-const hi Int)
(declare-const l Int)
(declare-const h Int)
(declare-const i Int)
(declare-const j Int)
(declare-const a Int)
(declare-const b Int)
(declare-const x Int)
(declare-const y Int)
(define-fun cap () Int 4294967296)
(assert (and (> n 0) (> s 0) (<= 0 o) (> w 0) (<= (+ o w) s)
             (<= 0 p) (> q 0) (<= (+ p q) s)
             (<= 0 lo) (< lo hi) (<= hi n) (<= 0 l) (< l h) (<= h n)))
(define-fun disjoint () Bool (or (<= hi l) (<= h lo) (<= (+ o w) p) (<= (+ p q) o)))
(define-fun common-index () Int (ite (>= lo l) lo l))
(define-fun common-byte () Int (ite (>= o p) o p))
(define-fun selected () Bool (and (<= lo i) (< i hi) (<= l j) (< j h)
    (<= o x) (< x (+ o w)) (<= p y) (< y (+ p q))))
; Normalized affine row facts, implied by equal positive stride.
(assert (and (=> (= i j) (= a b))
             (=> (< i j) (>= (- b a) s))
             (=> (> i j) (>= (- a b) s))))
; Disjoint classifier implies no common byte for any selected pair.
(push)(assert (and disjoint selected (= (+ a x) (+ b y))))(check-sat)(pop)
; If classifier says overlap, construct a common index and byte.
(push)(assert (and (not disjoint)
    (not (and (<= lo common-index) (< common-index hi)
              (<= l common-index) (< common-index h)
              (<= o common-byte) (< common-byte (+ o w))
              (<= p common-byte) (< common-byte (+ p q))))))(check-sat)(pop)
; Valid admitted row base and contained field fit the 32-bit address-space cap.
(push)(assert (and (<= 0 a) (<= (+ a s) cap)
    (or (< (+ a o) 0) (> (+ a o w) cap) (<= (+ a o w) (+ a o)))))(check-sat)(pop)
; Adjacent rows and adjacent lanes admit disjointness.
(push)(assert (and (= hi l) disjoint))(check-sat)(pop)
(push)(assert (and (= (+ o w) p) disjoint (< lo h) (< l hi)))(check-sat)(pop)
; Overlap and same row/byte witness are reachable.
(push)(assert (and (not disjoint) selected (= i j) (= (+ a x) (+ b y))))(check-sat)(pop)

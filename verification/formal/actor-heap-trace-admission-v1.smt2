; Abstract serialized optional trace allocation. Heap already open.
; No pointer provenance, allocator or C memory-ordering proof.
(set-logic QF_LIA)
(declare-const started Bool)
(declare-const active Bool)
(declare-const retired Bool)
(declare-const dead Bool)
(declare-const cap Int)
(declare-const alloc Int)
(declare-const freed Int)
(declare-const request Int)
(declare-const success Bool)
(declare-const ev Int) ; enable, enter, leave, retire, destroy
(define-fun inv ((st Bool)(ac Bool)(r Bool)(d Bool)(c Int)(a Int)(f Int)) Bool
 (and (=> ac (and st (not d))) (=> d (and r (not ac) (= c 0)))
 (=> (not d) (= f 0)) (<= 0 c) (<= c 65536) (<= 0 f) (<= f a) (<= a 1)
 (= (- a f) (ite (> c 0) 1 0))))
(define-fun attempt () Bool (and (= ev 0) (not dead) (not started) (not active) (not retired) (= cap 0) (<= 1 request) (<= request 65536)))
(define-fun publish () Bool (and attempt success))
(define-fun enter () Bool (and (= ev 1) (not dead) (not active) (not retired)))
(define-fun leave () Bool (and (= ev 2) active))
(define-fun retire () Bool (and (= ev 3) (not dead)))
(define-fun destroy () Bool (and (= ev 4) retired (not active) (not dead)))
(define-fun ns () Bool (or started enter))
(define-fun na () Bool (or enter (and active (not leave))))
(define-fun nr () Bool (or retired retire))
(define-fun nd () Bool (or dead destroy))
(define-fun nc () Int (ite destroy 0 (ite publish request cap)))
(define-fun nx () Int (+ alloc (ite publish 1 0)))
(define-fun nf () Int (+ freed (ite (and destroy (> cap 0)) 1 0)))
; Base and inductive accounting.
(push) (assert (not (inv false false false false 0 0 0))) (check-sat) (pop)
(assert (inv started active retired dead cap alloc freed))
(assert (and (<= 0 ev) (<= ev 4)))
(push) (assert (not (inv ns na nr nd nc nx nf))) (check-sat) (pop)
; Failed allocation leaves the observable state and ownership unchanged.
(push) (assert attempt) (assert (not success)) (assert (or (distinct ns started) (distinct na active) (distinct nr retired) (distinct nd dead) (distinct nc cap) (distinct nx alloc) (distinct nf freed))) (check-sat) (pop)
; No attempt after first turn, retirement, or duplicate publication.
(push) (assert attempt) (assert (or started retired (> cap 0))) (check-sat) (pop)
; After destruction, no live backing allocation remains.
(push) (assert destroy) (assert (or (distinct nx nf) (distinct nc 0))) (check-sat) (pop)
; Terminal states never change.
(push) (assert dead) (assert (or (distinct ns started) (distinct na active) (distinct nr retired) (distinct nd dead) (distinct nc cap) (distinct nx alloc) (distinct nf freed))) (check-sat) (pop)
; Weakened rules: publish on failure, allow late allocation, omit free accounting.
(push) (assert attempt) (assert (not success)) (assert (not (inv ns na nr nd request nx nf))) (check-sat) (pop)
(push) (assert (= ev 0)) (assert started) (assert (not dead)) (assert (not retired)) (assert (= cap 0)) (assert (<= 1 request)) (assert (<= request 65536)) (check-sat) (pop)
(push) (assert destroy) (assert (> cap 0)) (assert (not (inv ns na nr nd nc nx freed))) (check-sat) (pop)

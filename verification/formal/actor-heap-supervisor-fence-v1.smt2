; HOST MODEL: serialized linearization points, arbitrary finite worker count.
; Physical free requires exclusive supervisor ownership and fenced callers.
(set-logic QF_LIA)
(declare-const m Int)
(declare-const a Int) ; registered, loan outstanding
(declare-const b Int) ; entered release, loan outstanding
(declare-const c Int) ; release committed, call not returned
(declare-const d Int) ; returned, not joined
(declare-const j Int) ; joined
(declare-const s Bool) ; supervisor sentinel loan
(declare-const t Bool) ; active actor turn
(declare-const r Bool) ; retiring
(declare-const p Int) ; 0 live, 1 exclusive destruction claimed, 2 freed
(declare-const e Int)
(define-fun inv ((aa Int)(bb Int)(cc Int)(dd Int)(jj Int)(ss Bool)(tt Bool)(rr Bool)(pp Int)) Bool
 (and (>= m 1) (>= aa 0) (>= bb 0) (>= cc 0) (>= dd 0) (>= jj 0)
 (= (+ aa bb cc dd jj) m) (<= 0 pp) (<= pp 2)
 (=> (not ss) (= jj m))
 (=> (> pp 0) (and rr (not tt) (not ss) (= jj m)))))
; start, commit release, return, join, leave, retire, release sentinel,
; claim exclusive destruction, finish physical free.
(define-fun ok () Bool (or
 (and (= p 0) (or (and (= e 0) (not t) (> a 0))
 (and (= e 1) (> b 0)) (and (= e 2) (> c 0)) (and (= e 3) (> d 0))
 (and (= e 4) t) (and (= e 5) (not r))
 (and (= e 6) s r (not t) (= j m))
 (and (= e 7) r (not t) (not s) (= j m))))
 (and (= p 1) (= e 8))))
(define-fun hit ((k Int)) Bool (and ok (= e k)))
(define-fun na () Int (+ a (ite (hit 0) (- 1) 0)))
(define-fun nb () Int (+ b (ite (hit 0) 1 0) (ite (hit 1) (- 1) 0)))
(define-fun nc () Int (+ c (ite (hit 1) 1 0) (ite (hit 2) (- 1) 0)))
(define-fun nd () Int (+ d (ite (hit 2) 1 0) (ite (hit 3) (- 1) 0)))
(define-fun nj () Int (+ j (ite (hit 3) 1 0)))
(define-fun ns () Bool (and s (not (hit 6))))
(define-fun nt () Bool (and t (not (hit 4))))
(define-fun nr () Bool (or r (hit 5)))
(define-fun np () Int (+ p (ite (or (hit 7) (hit 8)) 1 0)))
(assert (>= m 1))
; Initialization.
(push) (assert (not (inv m 0 0 0 0 true true false 0))) (check-sat) (pop)
(assert (inv a b c d j s t r p))
(assert (and (<= 0 e) (<= e 8)))
; Inductive closure, denial stutters, claim is quiescent.
(push) (assert (not (inv na nb nc nd nj ns nt nr np))) (check-sat) (pop)
(push) (assert (not ok)) (assert (or (distinct a na)(distinct b nb)(distinct c nc)(distinct d nd)(distinct j nj)(distinct s ns)(distinct t nt)(distinct r nr)(distinct p np))) (check-sat) (pop)
(push) (assert (hit 7)) (assert (or (> (+ a b c d) 0) s t (not r))) (check-sat) (pop)
; Free is preceded by exclusive claim, terminal and monotone.
(push) (assert (hit 8)) (assert (or (distinct p 1) (distinct np 2) (distinct j m))) (check-sat) (pop)
(push) (assert (= p 2)) (assert ok) (check-sat) (pop)
(push) (assert (< np p)) (check-sat) (pop)
; Sentinel cannot be released while any external caller remains unjoined.
(push) (assert (hit 6)) (assert (< j m)) (check-sat) (pop)
; Once claim occurs, only finalization is admitted.
(push) (assert (= p 1)) (assert ok) (assert (distinct e 8)) (check-sat) (pop)
; Mutant: loan count alone ignores a released caller still inside its call.
(push) (assert (= p 0)) (assert r) (assert (not t)) (assert s) (assert (= (+ a b) 0)) (assert (> c 0)) (assert (< j m)) (check-sat) (pop)
; Mutant: zero worker loans does not imply joined workers even after return.
(push) (assert (= p 0)) (assert r) (assert (not t)) (assert s) (assert (= (+ a b c) 0)) (assert (> d 0)) (check-sat) (pop)
; Mutant: destroy without waiting for active turn/loan.
(push) (assert (= p 0)) (assert r) (assert t) (assert s) (assert (> a 0)) (check-sat) (pop)
; Mutant: a nonexclusive second claim on an already claimed allocation.
(push) (assert (= p 1)) (assert r) (assert (not t)) (assert (not s)) (assert (= j m)) (check-sat) (pop)

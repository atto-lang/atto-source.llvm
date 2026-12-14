; Abstract successful CAS linearization, full unsigned 64-bit domain.
; No fairness, compiler memory-model refinement or runtime registry proof.
(set-logic QF_BV)
(define-fun zero () (_ BitVec 64) #x0000000000000000)
(define-fun one () (_ BitVec 64) #x0000000000000001)
(define-fun maxid () (_ BitVec 64) #xfffffffffffffffe)
(define-fun allowed ((snapshot (_ BitVec 64)) (current (_ BitVec 64))) Bool
  (and (= snapshot current) (bvult snapshot maxid)))
(define-fun next ((snapshot (_ BitVec 64)) (current (_ BitVec 64))) (_ BitVec 64)
  (ite (allowed snapshot current) (bvadd snapshot one) current))
(declare-const cur (_ BitVec 64))
(declare-const s1 (_ BitVec 64))
(declare-const s2 (_ BitVec 64))
(define-fun n1 () (_ BitVec 64) (next s1 cur))
(define-fun n2 () (_ BitVec 64) (next s2 n1))
; 1 admitted IDs are nonzero and not the sentinel; 2 strictly increasing.
(push)(assert (allowed s1 cur))(assert (or (= n1 zero) (bvugt n1 maxid)))(check-sat)(pop)
(push)(assert (allowed s1 cur))(assert (not (bvugt n1 cur)))(check-sat)(pop)
; 3 rejected attempt stutters; 4 exhausted states absorb all attempts.
(push)(assert (not (allowed s1 cur)))(assert (distinct n1 cur))(check-sat)(pop)
(push)(assert (bvuge cur maxid))(assert (or (allowed s1 cur) (distinct n1 cur)))(check-sat)(pop)
; 5 stale snapshot cannot commit; 6 two admitted linearizations never duplicate.
(push)(assert (distinct s1 cur))(assert (allowed s1 cur))(check-sat)(pop)
(push)(assert (allowed s1 cur))(assert (allowed s2 n1))(assert (= n1 n2))(check-sat)(pop)
; 7 replay of the same successful snapshot cannot commit twice.
(push)(assert (allowed s1 cur))(assert (= s2 s1))(assert (allowed s2 n1))(check-sat)(pop)
; 8 two consecutive transitions cannot decrease the ledger.
(push)(assert (bvult n2 cur))(check-sat)(pop)
; 9-11 non-vacuity: ordinary, final valid, and stale replay.
(push)(assert (= cur zero))(assert (allowed s1 cur))(assert (= n1 one))(check-sat)(pop)
(push)(assert (= cur (bvsub maxid one)))(assert (allowed s1 cur))(assert (= n1 maxid))(assert (not (allowed s2 n1)))(check-sat)(pop)
(push)(assert (allowed s1 cur))(assert (= s2 s1))(assert (not (allowed s2 n1)))(check-sat)(pop)

; Abstract successful CAS linearization in last-issued representation.
; zero and MAX reserved. No claim of C++ memory-model refinement or fairness.
(set-logic QF_BV)
(declare-const last (_ BitVec 64))
(declare-const expected (_ BitVec 64))
(declare-const spurious Bool)
(define-fun MAX () (_ BitVec 64) #xffffffffffffffff)
(define-fun LAST () (_ BitVec 64) #xfffffffffffffffe)
(define-fun eligible () Bool (bvult expected LAST))
(define-fun commit () Bool (and eligible (= expected last) (not spurious)))
(define-fun id () (_ BitVec 64) (ite commit (bvadd expected #x0000000000000001) #x0000000000000000))
(define-fun updated () (_ BitVec 64) (ite commit id last))
; success: strict monotonicity, no sentinel, exact successor.
(push)(assert commit)(assert (or (not (bvult last updated)) (= id MAX) (= id #x0000000000000000)))(check-sat)(pop)
; failed compare or spurious failure: no mutation.
(push)(assert (not commit))(assert (distinct updated last))(check-sat)(pop)
; stale expectation cannot commit.
(push)(assert (distinct expected last))(assert commit)(check-sat)(pop)
; exhausted state cannot transition, regardless of expected/spurious.
(push)(assert (bvuge last LAST))(assert (or commit (distinct updated last)))(check-sat)(pop)
; next successful linearized issuance cannot equal previous issued identity.
(declare-const second (_ BitVec 64))
(push)(assert commit)(assert (bvult updated LAST))(assert (= second (bvadd updated #x0000000000000001)))(assert (not (bvult id second)))(check-sat)(pop)
; final valid issuance reachable.
(push)(assert commit)(assert (= id LAST))(check-sat)(pop)
; spurious failure at nonexhausted matching expectation.
(push)(assert eligible)(assert (= expected last))(assert spurious)(assert (not commit))(check-sat)(pop)
; weakened no-match guard can issue stale identity.
(push)(assert eligible)(assert (bvult expected last))(assert (not spurious))(assert (bvule (bvadd expected #x0000000000000001) last))(check-sat)(pop)
; unconditional wrapping fetch_add can reissue zero.
(push)(assert (= last MAX))(assert (= (bvadd last #x0000000000000001) #x0000000000000000))(check-sat)(pop)

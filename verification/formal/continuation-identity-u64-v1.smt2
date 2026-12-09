; Serialized identity abstraction of NativeSelectContinuationFence.
; Header blob bcebf672c7c7c1bdc2a9dff5b96b51179c7f0ec5.
; Assumes stable owner identity, authenticated ticket copies, distinct slots.
(set-logic QF_BV)
(declare-const next_id (_ BitVec 64))
(declare-const old_id (_ BitVec 64))
(declare-const generation (_ BitVec 64))
(declare-const old_generation (_ BitVec 64))
(define-fun zero () (_ BitVec 64) (_ bv0 64))
(define-fun one () (_ BitVec 64) (_ bv1 64))
(define-fun max () (_ BitVec 64) #xffffffffffffffff)
(assert (and (bvugt next_id zero) (bvugt generation zero)))
; Every issued identity is strictly below the high-water mark.
(assert (and (bvugt old_id zero) (bvult old_id next_id)))
(assert (and (bvugt old_generation zero) (bvule old_generation generation)))
; Guarded registration advances the high-water mark without wrapping.
(push)
(assert (distinct next_id max))
(assert (not (bvugt (bvadd next_id one) next_id)))(check-sat)
(pop)
; No previously issued identity can match the new slot identity.
(push)
(assert (distinct next_id max))(assert (= old_id next_id))(check-sat)
(pop)
; Earlier identities remain below the advanced high-water mark.
(push)
(assert (distinct next_id max))
(assert (not (bvult old_id (bvadd next_id one))))(check-sat)
(pop)
; Generation advance cannot wrap or match any old generation.
(push)
(assert (distinct generation max))
(assert (not (bvugt (bvadd generation one) old_generation)))(check-sat)
(pop)
; A stale ticket cannot match a newly registered slot in the same generation.
(push)
(assert (= old_generation generation))(assert (= old_id next_id))(check-sat)
(pop)
; Maximum-1 can be issued once; maximum is reserved as exhausted.
(push)
(assert (= next_id (bvsub max one)))
(assert (= (bvadd next_id one) max))(check-sat)
(pop)
; Mutation control: unchecked generation increment wraps at exhaustion.
(push)
(assert (= generation max))(assert (= (bvadd generation one) zero))(check-sat)
(pop)

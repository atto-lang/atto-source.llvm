; Unsigned machine-width row accounting, not C++ or compiler refinement.
(set-logic QF_BV)
(declare-const capacity (_ BitVec 64))
(declare-const length (_ BitVec 64))
(declare-const row (_ BitVec 64))
(define-fun admissible () Bool (bvult length capacity))
(define-fun next () (_ BitVec 64) (ite admissible (bvadd length (_ bv1 64)) length))
(assert (distinct capacity (_ bv0 64)))
(assert (bvule length capacity))
; Induction: bounds and monotonicity.
(push)(assert (bvugt next capacity))(check-sat)(pop)
(push)(assert (bvult next length))(check-sat)(pop)
; Successful append publishes exactly one new row, without exposing a tail.
(push)(assert admissible)(assert (not (bvult length next)))(check-sat)(pop)
(push)(assert admissible)(assert (bvuge row next))(assert (bvult row length))(check-sat)(pop)
; Rejected append preserves length.
(push)(assert (not admissible))(assert (distinct next length))(check-sat)(pop)
; Existing initialized rows remain valid.
(push)(assert (bvult row length))(assert (not (bvult row next)))(check-sat)(pop)
; Mutants: unchecked increment wraps; <= capacity accepts a full owner;
; capacity-based reads expose a not-yet-initialized row.
(push)(assert (= length (_ bv18446744073709551615 64)))(assert (bvult (bvadd length (_ bv1 64)) length))(check-sat)(pop)
(push)(assert (= length capacity))(assert (bvule length capacity))(assert (not admissible))(check-sat)(pop)
(push)(assert (bvult row capacity))(assert (not (bvult row length)))(check-sat)(pop)

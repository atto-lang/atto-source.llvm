; Native LLVM scalar-mask refinement of the checked local/literal chain.
; Scope: signed i64 values, ordered label bounds, one contribution per label.
; An OR of contributions extends membership to any finite admitted label set.
; Does not validate recognition, emission, the guest ABI, or allocator behavior.
; Run: z3 -smt2 scalar_mask_refinement.smt2
; Expected: six unsat, then two sat (negative controls).
(set-logic QF_BV)
(declare-const lo (_ BitVec 64))
(declare-const hi (_ BitVec 64))
(declare-const x (_ BitVec 64))
(declare-const y (_ BitVec 64))
(define-fun range ((v (_ BitVec 64))) Bool (and (bvsle lo v) (bvsle v hi)))
(define-fun residue ((v (_ BitVec 64))) (_ BitVec 64) (bvand v #x000000000000007f))
(define-fun shift ((v (_ BitVec 64))) (_ BitVec 64) (bvand v #x000000000000003f))
(define-fun low-word ((v (_ BitVec 64))) Bool (= (bvand v #x0000000000000040) #x0000000000000000))
(define-fun unit ((v (_ BitVec 64))) (_ BitVec 64) (bvshl #x0000000000000001 (shift v)))
(define-fun word ((v (_ BitVec 64)) (label (_ BitVec 64))) (_ BitVec 64)
  (ite (= (low-word v) (low-word label)) (unit label) #x0000000000000000))
(define-fun bit-hit ((v (_ BitVec 64)) (label (_ BitVec 64))) Bool
  (= (bvand (bvlshr (word v label) (shift v)) #x0000000000000001) #x0000000000000001))
(define-fun admitted () Bool (and (bvsle lo hi) (bvult (bvsub hi lo) #x0000000000000080)))
; 1: masked shift is always defined by LLVM i64 lshr.
(push)
(assert (bvuge (shift x) #x0000000000000040))
(check-sat)
(pop)
; 2: word/shift decomposition equals equality of absolute low-seven-bit residues.
(push)
(assert (distinct (and (= (low-word x) (low-word y)) (= (shift x) (shift y))) (= (residue x) (residue y))))
(check-sat)
(pop)
; 3: ordered signed bounds and wrapping difference <128 imply injective residues.
(push)
(assert admitted)
(assert (range x))
(assert (range y))
(assert (= (residue x) (residue y)))
(assert (distinct x y))
(check-sat)
(pop)
; 4: single contribution selected word and bit is exactly residue equality.
(push)
(assert (distinct (bit-hit x y) (= (residue x) (residue y))))
(check-sat)
(pop)
; 5: the signed range gate makes a label contribution exactly literal equality.
(push)
(assert admitted)
(assert (range y))
(assert (distinct (and (range x) (bit-hit x y)) (= x y)))
(check-sat)
(pop)
; 6: bit extraction distributes over OR: induction step for arbitrary label sets.
(declare-const a (_ BitVec 64))
(declare-const b (_ BitVec 64))
(define-fun extract ((w (_ BitVec 64))) Bool (= (bvand (bvlshr w (shift x)) #x0000000000000001) #x0000000000000001))
(push)
(assert (distinct (extract (bvor a b)) (or (extract a) (extract b))))
(check-sat)
(pop)
; Mutation 1: omit signed range gate; false positive exists.
(push)
(assert admitted)
(assert (range y))
(assert (not (range x)))
(assert (bit-hit x y))
(check-sat)
(pop)
; Mutation 2: omit shift mask; out-of-range LLVM shift operand exists.
(push)
(assert (bvuge x #x0000000000000040))
(check-sat)
(pop)

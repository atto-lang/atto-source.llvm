; Abstract ticket-domain admission model for OwnershipCfg.hpp.
; The implementation collects all CFG/entry origins before cross-checking.
; This incremental model requires the same disjointness on every insertion.
; Arbitrary 64-bit ticket IDs and arbitrary prior membership sets.
; It assumes a complete inventory, not authenticated LLVM store emission.
; ALL permits constant-array syntax on Z3 4.8 and newer.
(set-logic ALL)
(define-sort IDs () (Array (_ BitVec 64) Bool))
(declare-const loans IDs)
(declare-const entry IDs)
(declare-const writes IDs)
(declare-const t (_ BitVec 64))
(declare-const q (_ BitVec 64))
(define-fun empty () IDs ((as const IDs) false))
(define-fun safe ((l IDs) (e IDs) (w IDs) (i (_ BitVec 64))) Bool
  (not (and (select w i) (or (select l i) (select e i)))))
(define-fun admit-write () Bool
  (and (distinct t #x0000000000000000)
       (not (select writes t)) (not (select loans t)) (not (select entry t))))
(define-fun admit-loan () Bool (not (select writes t)))
; Base case at arbitrary q.
(push)
(assert (not (safe empty empty empty q)))
(check-sat)
(pop)
; Write insertion preserves domain separation at arbitrary q.
(push)
(assert (safe loans entry writes q))
(assert admit-write)
(assert (not (safe loans entry (store writes t true) q)))
(check-sat)
(pop)
; CFG lexical origin insertion preserves separation.
(push)
(assert (safe loans entry writes q))
(assert admit-loan)
(assert (not (safe (store loans t true) entry writes q)))
(check-sat)
(pop)
; Entry loan insertion preserves separation.
(push)
(assert (safe loans entry writes q))
(assert admit-loan)
(assert (not (safe loans (store entry t true) writes q)))
(check-sat)
(pop)
; No duplicate write or zero write can pass admission.
(push)
(assert admit-write)
(assert (or (select writes t) (= t #x0000000000000000)))
(check-sat)
(pop)
; Mutation: omit entry-domain cross-check. A collision is now possible.
(push)
(assert (distinct t #x0000000000000000))
(assert (not (select writes t)))
(assert (not (select loans t)))
(assert (select entry t))
(assert (not (safe loans entry (store writes t true) t)))
(check-sat)
(pop)
; Mutation: omit lexical-domain cross-check (even unreachable origin).
(push)
(assert (distinct t #x0000000000000000))
(assert (not (select writes t)))
(assert (select loans t))
(assert (not (select entry t)))
(assert (not (safe loans entry (store writes t true) t)))
(check-sat)
(pop)

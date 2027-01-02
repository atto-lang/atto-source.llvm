; Abstract synchronous completed-prefix rollback. Arbitrary positive bound N.
; Failed factory cleans its own incomplete object; destructor and backing
; release are synchronous and nonthrowing. No implementation refinement.
(set-logic QF_LIA)
(declare-const N Int)
(declare-const p Int)
(declare-const k Int)
(declare-const d Int)
(declare-const charged Bool)
(declare-const backing Bool)
(declare-const pn Int)
(declare-const kn Int)
(declare-const dn Int)
(declare-const chargedn Bool)
(declare-const backingn Bool)
(define-fun inv ((phase Int) (built Int) (dead Int) (charge Bool) (storage Bool)) Bool
  (and (<= 0 phase) (<= phase 3) (<= 0 dead) (<= dead built) (<= built N)
       (=> (= phase 0) (= dead 0)) (=> (>= phase 2) (= dead built))
       (= charge (< phase 3)) (= storage (< phase 2))))
(assert (> N 0))
(define-fun step () Bool
  (or
    ; successful construction extends completed prefix
    (and (= p 0) (< k N) (= pn p) (= kn (+ k 1)) (= dn d) (= chargedn charged) (= backingn backing))
    ; fault or caller exit enters cleanup
    (and (= p 0) (= pn 1) (= kn k) (= dn d) (= chargedn charged) (= backingn backing))
    ; destroy last remaining completed object
    (and (= p 1) (< d k) (= pn p) (= kn k) (= dn (+ d 1)) (= chargedn charged) (= backingn backing))
    ; synchronous backing release only after completed prefix drained
    (and (= p 1) (= d k) (= pn 2) (= kn k) (= dn d) (= chargedn charged) (not backingn))
    ; refund only after backing release
    (and (= p 2) (= pn 3) (= kn k) (= dn d) (not chargedn) (= backingn backing))))
; Base, admitted storage and zero initialized objects.
(push)
(assert (not (inv 0 0 0 true true)))
(check-sat)
(pop)
; All five transitions preserve conservation and phase/accounting invariants.
(push)
(assert (and (inv p k d charged backing) step))
(assert (not (inv pn kn dn chargedn backingn)))
(check-sat)
(pop)
; Backing cannot be freed while a completed object is still live.
(push)
(assert (and (inv p k d charged backing) step backing (not backingn) (< dn kn)))
(check-sat)
(pop)
; Refund cannot precede physical backing release in this abstract model.
(push)
(assert (and (inv p k d charged backing) step charged (not chargedn) backingn))
(check-sat)
(pop)
; Reverse-order cleanup index is inside the live initialized prefix.
(push)
(assert (and (inv p k d charged backing) (= p 1) (< d k)))
(assert (or (< (- k d 1) 0) (>= (- k d 1) k)))
(check-sat)
(pop)
; Missing drain guard permits free with live objects.
(push)
(assert (and (inv p k d charged backing) (= p 1) (< d k) (= pn 2) (= kn k) (= dn d) (not backingn)))
(check-sat)
(pop)
; A refund without storage-release guard admits backing still live.
(push)
(assert (and (inv p k d charged backing) (= p 1) (= d k) charged backing (not chargedn) (= backingn backing)))
(check-sat)
(pop)

; Abstract per-function identity allocator in OwnershipChecker.cpp.
; Source blob 56ff91e2c597cf9ec1e46df0699788ca13620ba4.
; next_binding_id and next_origin_id start at 1; zero rejects; unsigned
; postincrement may reach zero only after allocating UINT64_MAX.
; Apply independently to each namespace. This is not global identity proof.
; ALL permits constant-array syntax on Z3 4.8 and newer.
(set-logic ALL)
(define-sort ID () (_ BitVec 64))
(define-sort Inventory () (Array ID Bool))
(declare-const next ID)
(declare-const q ID)
(declare-const issued Inventory)
(define-fun zero () ID #x0000000000000000)
(define-fun one () ID #x0000000000000001)
(define-fun max-id () ID #xffffffffffffffff)
(define-fun empty () Inventory ((as const Inventory) false))
(define-fun invariant ((n ID) (s Inventory) (i ID)) Bool
  (=> (select s i) (and (distinct i zero) (or (= n zero) (bvult i n)))))
(define-fun admitted () Bool (distinct next zero))
(define-fun successor () ID (bvadd next one))
; Initially, every point of the inventory satisfies the invariant.
(push)
(assert (not (invariant one empty q)))
(check-sat)
(pop)
; The next admitted ID cannot be an already issued identity.
(push)
(assert admitted)
(assert (invariant next issued next))
(assert (select issued next))
(check-sat)
(pop)
; Adding the issued ID and advancing preserves the pointwise invariant.
(push)
(assert admitted)
(assert (invariant next issued q))
(assert (not (invariant successor (store issued next true) q)))
(check-sat)
(pop)
; UINT64_MAX can be issued once; the following counter must be zero.
(push)
(assert (= next max-id))
(assert (distinct successor zero))
(check-sat)
(pop)
; No nonterminal admitted step can decrease the counter.
(push)
(assert admitted)
(assert (distinct successor zero))
(assert (not (bvult next successor)))
(check-sat)
(pop)
; Exhaustion cannot admit a subsequent identity.
(push)
(assert (= next zero))
(assert admitted)
(check-sat)
(pop)
; Mutation: remove zero rejection and one additional step revives ID 1.
; A previously issued 1 is now reusable after the wrap.
(push)
(assert (= next zero))
(assert (select issued one))
(assert (= successor one))
(assert (select issued successor))
(check-sat)
(pop)

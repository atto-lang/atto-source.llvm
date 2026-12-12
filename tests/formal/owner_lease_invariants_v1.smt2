; AttoLang owner-backed inverted storage ABI v1 safety obligations.
; Integer arithmetic is mathematical (unbounded); MAX models uint64 exhaustion.
; Each query asks for a counterexample to one required safety property.
(set-logic QF_LIA)
(define-fun MAX_U64 () Int 18446744073709551615)

; 1. Stale-generation append denial is failure-atomic.
(push)
(declare-const currentGen Int)
(declare-const expectedGen Int)
(declare-const appendOk Bool)
(declare-const rowOut Int)
(declare-const genOut Int)
(assert (>= currentGen 1))
(assert (= appendOk (= currentGen expectedGen)))
(assert (=> (not appendOk) (and (= rowOut 0) (= genOut 0))))
(assert (not appendOk))
(assert (or (not (= rowOut 0)) (not (= genOut 0))))
(check-sat)
(pop)

; 2. Successful append advances exactly once and never wraps uint64.
(push)
(declare-const genBefore Int)
(declare-const genAfter Int)
(declare-const appendSuccess Bool)
(assert (and (>= genBefore 1) (<= genBefore MAX_U64)))
(assert (=> appendSuccess (< genBefore MAX_U64)))
(assert (=> appendSuccess (= genAfter (+ genBefore 1))))
(assert (and appendSuccess
             (or (not (< genBefore MAX_U64))
                 (not (= genAfter (+ genBefore 1))))))
(check-sat)
(pop)

; 3. Append is denied while any reader or writer lease is live.
(push)
(declare-const readers Int)
(declare-const writer Bool)
(declare-const appendAdmitted Bool)
(assert (>= readers 0))
(assert (= appendAdmitted (and (= readers 0) (not writer))))
(assert appendAdmitted)
(assert (or (> readers 0) writer))
(check-sat)
(pop)

; 4. A writer is exclusive with both readers and other writers.
(push)
(declare-const activeReaders Int)
(declare-const activeWriter Bool)
(declare-const writeLeaseAdmitted Bool)
(assert (>= activeReaders 0))
(assert (= writeLeaseAdmitted
           (and (= activeReaders 0) (not activeWriter))))
(assert writeLeaseAdmitted)
(assert (or (> activeReaders 0) activeWriter))
(check-sat)
(pop)

; 5. A read lease cannot be admitted while a writer is active.
(push)
(declare-const writerActive Bool)
(declare-const readLeaseAdmitted Bool)
(assert (= readLeaseAdmitted (not writerActive)))
(assert readLeaseAdmitted)
(assert writerActive)
(check-sat)
(pop)

; 6. Final retirement requires no scopes, registry leases or direct leases.
(push)
(declare-const phase Int) ; ACTIVE=0, RETIRING=1, RETIRED=2
(declare-const scopes Int)
(declare-const registryLeases Int)
(declare-const directLeases Int)
(declare-const ownerOpen Bool)
(declare-const finishRetirement Bool)
(assert (and (>= scopes 0) (>= registryLeases 0) (>= directLeases 0)))
(assert (= finishRetirement
           (and (= phase 1) (= scopes 0) (= registryLeases 0)
                (= directLeases 0) ownerOpen)))
(assert finishRetirement)
(assert (or (> scopes 0) (> registryLeases 0) (> directLeases 0)))
(check-sat)
(pop)

; 7. Guest registry acquisition is ACTIVE-only.
(push)
(declare-const guestPhase Int)
(declare-const guestAcquire Bool)
(assert (= guestAcquire (= guestPhase 0)))
(assert guestAcquire)
(assert (= guestPhase 1))
(check-sat)
(pop)

; 8. Trusted direct lease during RETIRING still requires an existing live
; execution scope and an open owner; that lease pins final reclamation.
(push)
(declare-const directPhase Int)
(declare-const directScopes Int)
(declare-const directOwnerOpen Bool)
(declare-const directAcquire Bool)
(assert (= directAcquire
           (and (= directPhase 1) (> directScopes 0) directOwnerOpen)))
(assert directAcquire)
(assert (or (= directScopes 0) (not directOwnerOpen)))
(check-sat)
(pop)

; 9. A lease is valid only for the exact current owner generation.
(push)
(declare-const ownerGeneration Int)
(declare-const leaseGeneration Int)
(declare-const leaseValid Bool)
(assert (and (>= ownerGeneration 1) (>= leaseGeneration 1)))
(assert (= leaseValid (= ownerGeneration leaseGeneration)))
(assert leaseValid)
(assert (not (= ownerGeneration leaseGeneration)))
(check-sat)
(pop)

; 10. Cell bounds are checked using subtraction, so offset+width cannot wrap
; or exceed the allocation extent.
(push)
(declare-const extent Int)
(declare-const offset Int)
(declare-const width Int)
(assert (and (>= extent 0) (>= offset 0) (> width 0)))
(assert (<= offset extent))
(assert (<= width (- extent offset)))
(assert (> (+ offset width) extent))
(check-sat)
(pop)

; MODEL_ONLY: owner-relative byte extent and selected byte writes.
; No pointer provenance, host/guest ABI or LLVM memory-model proof.
(set-logic QF_AUFBV)
(declare-const extent (_ BitVec 64))
(declare-const offset (_ BitVec 64))
(declare-const width (_ BitVec 64))
(declare-const index (_ BitVec 64))
(declare-const bytes (Array (_ BitVec 64) (_ BitVec 8)))
(declare-const value (_ BitVec 64))
(define-fun one () (_ BitVec 64) #x0000000000000001)
(define-fun eight () (_ BitVec 64) #x0000000000000008)
(assert (or (= width one) (= width eight)))
(define-fun admitted () Bool (and (bvule offset extent) (bvule width (bvsub extent offset))))
(define-fun end () (_ BitVec 64) (bvadd offset width))
(define-fun w1 () (Array (_ BitVec 64) (_ BitVec 8)) (store bytes offset ((_ extract 7 0) value)))
(define-fun w8 () (Array (_ BitVec 64) (_ BitVec 8))
 (store (store (store (store (store (store (store w1 (bvadd offset one) ((_ extract 15 8) value))
 (bvadd offset (_ bv2 64)) ((_ extract 23 16) value)) (bvadd offset (_ bv3 64)) ((_ extract 31 24) value))
 (bvadd offset (_ bv4 64)) ((_ extract 39 32) value)) (bvadd offset (_ bv5 64)) ((_ extract 47 40) value))
 (bvadd offset (_ bv6 64)) ((_ extract 55 48) value)) (bvadd offset (_ bv7 64)) ((_ extract 63 56) value)))
(define-fun after () (Array (_ BitVec 64) (_ BitVec 8)) (ite admitted (ite (= width one) w1 w8) bytes))
; Validated end cannot wrap or exceed extent.
(push)(assert admitted)(assert (or (bvult end offset) (bvugt end extent)))(check-sat)(pop)
; Every changed byte lies within the requested range.
(push)(assert admitted)(assert (or (bvult index offset) (bvuge index end)))(assert (distinct (select bytes index) (select after index)))(check-sat)(pop)
; Rejection preserves all memory.
(push)(assert (not admitted))(assert (distinct bytes after))(check-sat)(pop)
; Boolean store affects exactly one byte; round-trip raw byte.
(push)(assert admitted)(assert (= width one))(assert (distinct (select after offset) ((_ extract 7 0) value)))(check-sat)(pop)
; Little-endian reconstruction of wide store preserves all 64 bits.
(define-fun loaded () (_ BitVec 64)
 (concat (select after (bvadd offset (_ bv7 64))) (select after (bvadd offset (_ bv6 64)))
 (select after (bvadd offset (_ bv5 64))) (select after (bvadd offset (_ bv4 64)))
 (select after (bvadd offset (_ bv3 64))) (select after (bvadd offset (_ bv2 64)))
 (select after (bvadd offset one)) (select after offset)))
(push)(assert admitted)(assert (= width eight))(assert (distinct loaded value))(check-sat)(pop)
; Weak add-first guard wraps and incorrectly admits.
(push)(assert (bvule end extent))(assert (not admitted))(assert (bvult end offset))(check-sat)(pop)
; Wide store substituted for one-byte store corrupts an unrelated byte.
(push)(assert admitted)(assert (= width one))(assert (= index end))(assert (distinct (select w8 index) (select bytes index)))(check-sat)(pop)
; Positive controls at exact end, including high unsigned boundary.
(push)(assert admitted)(assert (= end extent))(assert (= width eight))(check-sat)(pop)
(push)(assert admitted)(assert (= end #xffffffffffffffff))(check-sat)(pop)

; Full-width direct bit-vector remainder proof for admitted power-of-two divisors.
(set-logic QF_BV)
(set-option :timeout 10000)
(declare-const k (_ BitVec 64))
(assert (bvsge k (_ bv0 64)))
; n=1
(push) (assert (distinct (bvsrem k (_ bv1 64)) (bvand k (_ bv0 64)))) (check-sat) (pop)
; n=2
(push) (assert (distinct (bvsrem k (_ bv2 64)) (bvand k (_ bv1 64)))) (check-sat) (pop)
; n=4
(push) (assert (distinct (bvsrem k (_ bv4 64)) (bvand k (_ bv3 64)))) (check-sat) (pop)
; n=8
(push) (assert (distinct (bvsrem k (_ bv8 64)) (bvand k (_ bv7 64)))) (check-sat) (pop)
; n=16
(push) (assert (distinct (bvsrem k (_ bv16 64)) (bvand k (_ bv15 64)))) (check-sat) (pop)
; n=32
(push) (assert (distinct (bvsrem k (_ bv32 64)) (bvand k (_ bv31 64)))) (check-sat) (pop)
; n=64
(push) (assert (distinct (bvsrem k (_ bv64 64)) (bvand k (_ bv63 64)))) (check-sat) (pop)
; n=128
(push) (assert (distinct (bvsrem k (_ bv128 64)) (bvand k (_ bv127 64)))) (check-sat) (pop)
; n=256
(push) (assert (distinct (bvsrem k (_ bv256 64)) (bvand k (_ bv255 64)))) (check-sat) (pop)
; n=512
(push) (assert (distinct (bvsrem k (_ bv512 64)) (bvand k (_ bv511 64)))) (check-sat) (pop)
; n=1024
(push) (assert (distinct (bvsrem k (_ bv1024 64)) (bvand k (_ bv1023 64)))) (check-sat) (pop)
; n=2048
(push) (assert (distinct (bvsrem k (_ bv2048 64)) (bvand k (_ bv2047 64)))) (check-sat) (pop)
; n=4096
(push) (assert (distinct (bvsrem k (_ bv4096 64)) (bvand k (_ bv4095 64)))) (check-sat) (pop)
; n=8192
(push) (assert (distinct (bvsrem k (_ bv8192 64)) (bvand k (_ bv8191 64)))) (check-sat) (pop)
; n=16384
(push) (assert (distinct (bvsrem k (_ bv16384 64)) (bvand k (_ bv16383 64)))) (check-sat) (pop)
; n=32768
(push) (assert (distinct (bvsrem k (_ bv32768 64)) (bvand k (_ bv32767 64)))) (check-sat) (pop)
; n=65536
(push) (assert (distinct (bvsrem k (_ bv65536 64)) (bvand k (_ bv65535 64)))) (check-sat) (pop)
(push) (assert (= k (_ bv9223372036854775807 64))) (assert (= (bvsrem k (_ bv65536 64)) (_ bv65535 64))) (check-sat) (pop)
(push) (assert (= k (_ bv9223372036854710272 64))) (assert (= (bvsrem k (_ bv65536 64)) (_ bv0 64))) (check-sat) (pop)

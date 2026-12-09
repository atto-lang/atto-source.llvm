; Cursor arithmetic model of ores_native_periodic_next.
; due = floor((now-epoch)/period), cap = floor((INT64_MAX-epoch)/period).
; Under 0 <= epoch <= now <= INT64_MAX and positive period, 0 <= due <= cap <= limit.
; This abstracts quotient calculation and timestamp multiplication, not emitted IR or scheduling.
(set-logic QF_LIA)
(declare-const last Int)
(declare-const due Int)
(declare-const cap Int)
(declare-const candidate Int)
(define-fun limit () Int 9223372036854775807)
(define-fun domain () Bool (and (<= 0 last) (< last limit) (<= 0 due) (<= due cap) (<= cap limit)))
(define-fun next () Int (+ last 1))
(define-fun idx () Int (ite (> due next) due next))
(define-fun admitted () Bool (and (< idx limit) (<= idx cap)))
(define-fun skipped () Int (- idx next))
; Monotone cursor, no skipped-count underflow, and no successor overflow.
(push) (assert domain) (assert admitted) (assert (or (<= idx last) (< skipped 0) (> (+ idx 1) limit))) (check-sat) (pop)
; Chosen index meets both bounds and is the least such index.
(push) (assert domain) (assert admitted) (assert (or (< idx due) (< idx next) (and (>= candidate due) (>= candidate next) (< candidate idx)))) (check-sat) (pop)
; Admission bounds imply index is representable and within abstract timestamp capacity.
(push) (assert domain) (assert admitted) (assert (or (< idx 1) (> idx cap) (>= idx limit))) (check-sat) (pop)
; Skips exactly the missed periods beyond the first available index.
(push) (assert domain) (assert admitted) (assert (distinct skipped (ite (> due next) (- due next) 0))) (check-sat) (pop)
; If no release can fit, no index satisfying all constraints exists.
(push) (assert domain) (assert (not admitted)) (assert (and (>= candidate next) (>= candidate due) (< candidate limit) (<= candidate cap))) (check-sat) (pop)
; Mutations: ignoring the last cursor, omitting capacity, omitting successor reservation.
(push) (assert domain) (assert (< due next)) (assert (<= due last)) (check-sat) (pop)
(push) (assert domain) (assert (< idx limit)) (assert (> idx cap)) (check-sat) (pop)
(push) (assert domain) (assert (<= idx cap)) (assert (= idx limit)) (check-sat) (pop)

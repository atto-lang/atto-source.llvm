; Abstract one-iteration refinement of the standalone scalar native loop CFG.
; Based on LLVM #1328's condition/body/update/exit and lexical transfer design.
; NOT an extracted proof of the emitter, arbitrary programs, or termination.
; Model: guard may trap; body does one checked add then normal/continue/break/return;
; for-update does one checked add. State observations include write values and
; body/update attempt counters. Trap is terminal, not an ordinary return.
(set-logic ALL)
(declare-datatypes () ((State (st (pc Int) (value Int) (body-attempts Int) (update-attempts Int)))))
(define-fun lo () Int (- 9223372036854775808))
(define-fun hi () Int 9223372036854775807)
(define-fun valid ((x Int)) Bool (and (<= lo x) (<= x hi)))
(declare-const n Int)
(declare-const body-delta Int)
(declare-const update-delta Int)
(declare-const guard Bool)
(declare-const guard-traps Bool)
; action: 0 normal, 1 continue, 2 break, 3 return
(declare-const action Int)
(assert (and (valid n) (valid body-delta) (valid update-delta) (<= 0 action) (<= action 3)))
; pc: 0 header, 1 body, 2 update, 3 exit, 4 return, 5 trap, 6 next iteration
(define-fun body-result () Int (+ n body-delta))
(define-fun update-result () Int (+ body-result update-delta))
; Independent source-level case specification; no CFG stepping or block labels.
(define-fun source-result () State
  (ite guard-traps (st 5 n 0 0)
    (ite (not guard) (st 3 n 0 0)
      (ite (not (valid body-result)) (st 5 n 1 0)
        (ite (= action 2) (st 3 body-result 1 0)
          (ite (= action 3) (st 4 body-result 1 0)
            (ite (valid update-result) (st 6 update-result 1 1)
              (st 5 body-result 1 1))))))))
; Microstep model of the emitted control edges. A terminal block is absorbing.
; Mutants: 1 continue bypasses update; 2 break runs update; 3 return runs update;
; 4 false guard enters body; 5 unchecked update publishes out-of-range value.
(define-fun step ((s State) (mutant Int)) State
  (let ((v (value s)) (b (body-attempts s)) (u (update-attempts s)))
    (ite (= (pc s) 0)
      (st (ite guard-traps 5 (ite (or guard (= mutant 4)) 1 3)) v b u)
      (ite (= (pc s) 1)
        (let ((next (+ v body-delta)))
          (ite (valid next)
            (st (ite (= action 2) (ite (= mutant 2) 2 3)
                  (ite (= action 3) (ite (= mutant 3) 2 4)
                    (ite (and (= action 1) (= mutant 1)) 6 2))) next (+ b 1) u)
            (st 5 v (+ b 1) u)))
        (ite (= (pc s) 2)
          (let ((next (+ v update-delta)))
            (ite (or (valid next) (= mutant 5))
              (st 6 next b (+ u 1))
              (st 5 v b (+ u 1))))
          s)))))
(define-fun run ((m Int)) State (step (step (step (st 0 n 0 0) m) m) m))
(define-fun actual () State (run 0))
; 1. Refinement for all admitted 64-bit operands and abstract branch choices.
(push) (assert (distinct actual source-result)) (check-sat) (pop)
; 2. False guard never visits body/update.
(push) (assert (and (not guard-traps) (not guard) (or (distinct (pc actual) 3) (distinct (value actual) n) (distinct (body-attempts actual) 0) (distinct (update-attempts actual) 0)))) (check-sat) (pop)
; 3. Successful continue and ordinary fallthrough attempt exactly one update.
(push) (assert (and (not guard-traps) guard (valid body-result) (or (= action 0) (= action 1)) (distinct (update-attempts actual) 1))) (check-sat) (pop)
; 4. Break/return never execute update after successfully completing the body.
(push) (assert (and (not guard-traps) guard (valid body-result) (or (= action 2) (= action 3)) (distinct (update-attempts actual) 0))) (check-sat) (pop)
; 5. No checked operation can publish a value outside signed 64-bit range.
(push) (assert (not (valid (value actual)))) (check-sat) (pop)
; 6. A failing update preserves the successfully committed body value.
(push) (assert (and (not guard-traps) guard (valid body-result) (or (= action 0) (= action 1)) (not (valid update-result)) (or (distinct (pc actual) 5) (distinct (value actual) body-result)))) (check-sat) (pop)
; 7. A guard/body trap cannot reach update.
(push) (assert (and (or guard-traps (and guard (not (valid body-result)))) (or (distinct (pc actual) 5) (distinct (update-attempts actual) 0) (distinct (value actual) n)))) (check-sat) (pop)
; Five deliberately broken CFG variants each must have a counterexample.
(push) (assert (distinct (run 1) source-result)) (check-sat) (pop)
(push) (assert (distinct (run 2) source-result)) (check-sat) (pop)
(push) (assert (distinct (run 3) source-result)) (check-sat) (pop)
(push) (assert (distinct (run 4) source-result)) (check-sat) (pop)
(push) (assert (distinct (run 5) source-result)) (check-sat) (pop)

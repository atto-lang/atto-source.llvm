;; Indirect calls in every place that the compiler treats differently. That this is lowered at all is the test: the tool
;; has to find the clamp of each call in the machine code again. No turn is run.
(module $guest
  (import "env" "memory" (memory 2 2))
  (type $none (func))
  (type $one (func (param i64) (result i64)))
  (type $many (func (param i64 i64 i64 i64 i64 i64 i64 i64 i64 i64 i64 i64 i64 i64 i64 i64 i64 i64 i64 i64) (result i64)))
  (type $mixed (func (param f64 i32 f32 i64 f64 i32 f64 i64 f64 f64 f64 f64 f64 f64) (result f64)))
  (table 8 8 funcref)
  (elem (i32.const 0) $f_none $f_one $f_many $f_mixed $tail $loop $nested $both)
  (func $f_none (type $none))
  (func $f_one (type $one) (i64.mul (local.get 0) (i64.const 3)))
  (func $f_many (type $many) (i64.sub (local.get 0) (local.get 19)))
  (func $f_mixed (type $mixed) (f64.add (local.get 0) (local.get 13)))

  ;; in the last place, where it can become a jump
  (func $tail (type $one) (call_indirect (type $one) (local.get 0) (i32.wrap_i64 (local.get 0))))
  (func $loop (type $one) (local $i i32) (local $sum i64)
    (loop $again
      (local.set $sum (i64.add (local.get $sum) (call_indirect (type $one) (local.get $sum) (local.get $i))))
      (if (i64.eqz (i64.and (local.get $sum) (i64.const 5))) (then (call_indirect (type $none) (i32.const 0))))
      (local.set $i (i32.add (local.get $i) (i32.const 1)))
      (br_if $again (i64.lt_u (i64.extend_i32_u (local.get $i)) (local.get 0))))
    (local.get $sum))
  ;; the result of one is the target of the next, and an argument
  (func $nested (type $one)
    (call_indirect (type $one)
      (call_indirect (type $one) (local.get 0) (i32.const 1))
      (i32.wrap_i64 (call_indirect (type $one) (i64.add (local.get 0) (i64.const 1)) (i32.wrap_i64 (local.get 0))))))
  ;; one call after either of two ways, one of them with a call of its own
  (func $both (type $one) (local $x i64)
    (if (i64.gt_s (local.get 0) (i64.const 9))
      (then (local.set $x (call_indirect (type $one) (local.get 0) (i32.const 5))))
      (else (local.set $x (i64.load (i32.wrap_i64 (local.get 0))))))
    (i64.add (local.get $x) (call_indirect (type $one) (local.get $x) (i32.wrap_i64 (local.get $x)))))

  (func (export "turn") (param $self i64) (param $state i32) (param $input i32)
        (param $input_length i32) (param $output i32) (param $capacity i32) (result i64)
    (local $a i64) (local $slot i32)
    (local.set $a (i64.load (local.get $input)))
    (local.set $slot (i32.wrap_i64 (local.get $a)))
    (i64.store (local.get $output)
      (i64.add
        (call_indirect (type $many)
          (local.get $a) (i64.const 1) (local.get $self) (i64.load offset=8 (local.get $input)) (i64.const 4)
          (i64.load offset=16 (local.get $input)) (i64.const 6) (local.get $self) (i64.const 8) (local.get $a)
          (local.get $a) (i64.load offset=24 (local.get $input)) (local.get $self) (i64.const 13) (i64.const 14)
          (local.get $a) (i64.const 16) (local.get $self) (i64.load offset=32 (local.get $input)) (local.get $a)
          (local.get $slot))
        (i64.reinterpret_f64
          (call_indirect (type $mixed)
            (f64.load (local.get $input)) (local.get $slot) (f32.load (local.get $input)) (local.get $a) (f64.const 1)
            (i32.const 2) (f64.const 3) (local.get $self) (f64.const 4) (f64.const 5) (f64.const 6) (f64.const 7)
            (f64.load offset=8 (local.get $input)) (f64.const 9)
            (i32.load offset=4 (local.get $input))))))
    (call_indirect (type $none) (local.get $slot))
    (i64.const 8)))

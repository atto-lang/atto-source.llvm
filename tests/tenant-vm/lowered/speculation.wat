;; One of each guest operation that a mispredicted check could aim outside the actor. Each result is
;; used after the operation, so none can become a tail call. Input is op, a, b as i64.
(module $guest
  (import "env" "memory" (memory 2 2))
  (type $wanted (func (param i64) (result i64)))
  (type $other (func (param i64 i64) (result i64)))
  (table 4 4 funcref)
  (elem (i32.const 0) $right)   ;; slot 0: the type that call_indirect asks for
  (elem (i32.const 1) $wrong)   ;; slot 1: another type. Slots 2 and 3 are empty.
  (func $right (type $wanted) (i64.add (local.get 0) (i64.const 1000)))
  (func $wrong (type $other) (i64.const 666))

  (func (export "turn") (param $self i64) (param $state i32) (param $input i32)
        (param $input_length i32) (param $output i32) (param $capacity i32) (result i64)
    (local $a i64) (local $b i64) (local $value i64)
    (local.set $a (i64.load offset=8 (local.get $input)))
    (local.set $b (i64.load offset=16 (local.get $input)))
    (block $done
      (block $seven (block $six (block $five (block $four
      (block $call (block $poke (block $peek_far (block $peek
        (br_table $peek $peek_far $poke $call $four $five $six $seven
                  $four $five $six $seven $four $five $six $seven $four $five $six $seven $done
                  (i32.wrap_i64 (i64.load (local.get $input)))))
      (local.set $value (i64.load (i32.wrap_i64 (local.get $a))))
      (br $done))
      ;; within the region on its own, so that clang cannot prove the access always traps
      (local.set $value (i64.load offset=100000 (i32.wrap_i64 (local.get $a))))
      (br $done))
      (i64.store (i32.wrap_i64 (local.get $a)) (local.get $b))
      (br $done))
      (local.set $value (call_indirect (type $wanted) (local.get $b) (i32.wrap_i64 (local.get $a))))
      (br $done))
      ;; enough distinct cases that clang would build a jump table if it were allowed to
      (local.set $value (i64.mul (local.get $a) (local.get $b)))
      (br $done))
      (local.set $value (i64.xor (local.get $a) (local.get $b)))
      (br $done))
      (local.set $value (i64.rotl (local.get $a) (local.get $b)))
      (br $done))
      (local.set $value (i64.sub (local.get $a) (local.get $b))))
    (i64.store (local.get $output) (local.get $value))
    (i64.const 8)))

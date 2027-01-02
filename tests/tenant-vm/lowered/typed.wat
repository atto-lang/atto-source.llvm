;; An actor in the form that `atto-nominal-wasm --tenant-vm` writes, which also does what that compiler never would.
;; A message is two i64: an operation and a value.
;;   0  add the value. The state has the sum twice, and both must always agree.
;;   1  say that the state is at the value
;;   2  say that the state has the value as its length
;;   3  add one, then trap
;;   4  add one, then return the value instead of a reply
;;   5  send 16 bytes at the value to itself, and reply with what the host said
;;   6  send itself the message "add the value", and reply with what the host said
;;   7  the same, then trap
;;   8  the same, then refuse the message that asked for it
;; The reply is four i64: the sum, its copy, how often the actor started, and the turn's number.
(module
  (import "env" "memory" (memory 2 2))
  (import "env" "atto_vm_send" (func $send (param i64 i32 i32) (result i32)))
  (@custom "atto.tenant.actors.v1" "state_bytes\t64\nactor\tPair\nstate\tatto.state.v1.0000000000000000000000000000000000000000000000000000000000000001\nmessage\tint\tatto.type.v1.6da88c34ba124c41f977db66a4fc5c1a951708d285c81bb0d47c3206f4c27ca8\tI\n")
  (global $at (mut i32) (i32.const 1024))
  (global $length (mut i32) (i32.const 0))
  ;; At 1024: the sum, a word that is always 7, the copy of the sum, and the starts.
  (func $add (param $n i64)
    (i64.store (i32.const 1024) (i64.add (i64.load (i32.const 1024)) (local.get $n)))
    (i64.store (i32.const 1040) (i64.add (i64.load (i32.const 1040)) (local.get $n))))
  (func (export "atto_state_at") (result i32) (global.get $at))
  (func (export "atto_state_length") (result i32) (global.get $length))
  (func (export "atto_restore") (param $length i32)
    (if (i32.ne (local.get $length) (i32.const 32)) (then unreachable))
    (if (i64.ne (i64.load (i32.const 1032)) (i64.const 7)) (then unreachable))
    (global.set $length (local.get $length)))
  (func (export "atto_turn_0") (param $in i32) (param $size i32) (param $out i32) (param $room i32) (param $turn i64) (result i64)
    (local $op i64) (local $value i64) (local $said i64)
    (if (i32.eqz (local.get $size)) (then
      (i64.store (i32.const 1032) (i64.const 7))
      (i64.store (i32.const 1048) (i64.add (i64.load (i32.const 1048)) (i64.const 1)))
      (global.set $length (i32.const 32))
      (return (i64.const 0))))
    (if (i32.ne (local.get $size) (i32.const 16)) (then (return (i64.const -2))))
    (local.set $op (i64.load (local.get $in)))
    (local.set $value (i64.load offset=8 (local.get $in)))
    (local.set $said (local.get $turn))
    (if (i64.eqz (local.get $op)) (then (call $add (local.get $value))))
    (if (i64.eq (local.get $op) (i64.const 1)) (then (global.set $at (i32.wrap_i64 (local.get $value)))))
    (if (i64.eq (local.get $op) (i64.const 2)) (then (global.set $length (i32.wrap_i64 (local.get $value)))))
    (if (i64.eq (local.get $op) (i64.const 3)) (then (call $add (i64.const 1)) unreachable))
    (if (i64.eq (local.get $op) (i64.const 4)) (then (call $add (i64.const 1)) (return (local.get $value))))
    (if (i64.eq (local.get $op) (i64.const 5)) (then
      (local.set $said (i64.extend_i32_u (call $send (i64.const 0) (i32.wrap_i64 (local.get $value)) (i32.const 16))))))
    (if (i64.ge_u (local.get $op) (i64.const 6)) (then
      (i64.store (i32.const 2048) (i64.const 0))
      (i64.store (i32.const 2056) (local.get $value))
      (local.set $said (i64.extend_i32_u (call $send (i64.const 0) (i32.const 2048) (i32.const 16))))))
    (if (i64.eq (local.get $op) (i64.const 7)) (then unreachable))
    (if (i64.eq (local.get $op) (i64.const 8)) (then (return (i64.const -2))))
    (i64.store (local.get $out) (i64.load (i32.const 1024)))
    (i64.store offset=8 (local.get $out) (i64.load (i32.const 1040)))
    (i64.store offset=16 (local.get $out) (i64.load (i32.const 1048)))
    (i64.store offset=24 (local.get $out) (local.get $said))
    (i64.const 32)))

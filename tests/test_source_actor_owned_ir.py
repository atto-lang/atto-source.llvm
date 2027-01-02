#!/usr/bin/env python3
"""Source-free adversarial tests for exact native actor owned-token IR evidence.

Synthetic LLVM IR is NOT real Oreslang source-compilation evidence.
"""
import importlib.util
import pathlib
import unittest

harness = pathlib.Path(__file__).with_name("source_actor_e2e.py")
spec = importlib.util.spec_from_file_location("source_actor_e2e", harness)
assert spec and spec.loader
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)
verify = module.verify_native_owned_ir

PREVIOUS = "%previous.actor.owned.token"
DOUBLED = "%doubled.actor.owned.token"
NEW = "ores_actor_i64_heap_scoped_try_new"
DROP = "ores_actor_i64_heap_scoped_drop"


def stack_token(name, words=3):
    return f"  {name} = alloca [{words} x i64], align 8"


def call(kind, token):
    if kind == NEW:
        return (f"  {token}.status = call i32 @{kind}"
                f"(ptr %heap, i64 %domain, i64 %epoch, i64 %value, ptr {token})")
    return f"  call void @{kind}(ptr %heap, i64 %domain, i64 %epoch, ptr {token})"


def branch_on_result(token, ok, denied):
    return (f"  {token}.issued = icmp ne i32 {token}.status, 0\n"
            f"  br i1 {token}.issued, label %{ok}, label %{denied}")


FIRST_BRANCH = branch_on_result(PREVIOUS, "alloc.ok", "alloc.denied")
SECOND_BRANCH = branch_on_result(DOUBLED, "alloc.ok1", "alloc.denied1")


PANIC = "  call void @oreslang_source_actor_panic()"


def panic_exit(label, *drops):
    return "\n".join([f"{label}:", *(call(DROP, t) for t in drops), PANIC, "  ret i64 0", ""])


def good(first_denied=(), second_denied=(PREVIOUS,)):
    """Each allocation can fail, and then drops only what was issued before it."""
    return "\n".join([
        "; ModuleID = 'owned-actor'",
        f"declare i32 @{NEW}(ptr, i64, i64, i64, ptr)",
        f"declare void @{DROP}(ptr, i64, i64, ptr)",
        "declare void @oreslang_source_actor_panic()",
        "define i64 @actor_handler(ptr %heap, i64 %domain, i64 %epoch, i64 %value, i1 %overflow) {",
        "entry:",
        stack_token(PREVIOUS),
        call(NEW, PREVIOUS),
        FIRST_BRANCH,
        "",
        panic_exit("alloc.denied", *first_denied),
        "alloc.ok:",
        stack_token(DOUBLED),
        call(NEW, DOUBLED),
        SECOND_BRANCH,
        "",
        panic_exit("alloc.denied1", *second_denied),
        "alloc.ok1:",
        call(DROP, DOUBLED),
        call(DROP, PREVIOUS),
        "  ret i64 3",
        "}",
    ])


def with_panics(first=(PREVIOUS,), second=(DOUBLED, PREVIOUS)):
    """One panic exit while `previous` is live and one while both are."""
    return good().replace(
        stack_token(DOUBLED), "  br i1 %overflow, label %mul.trap, label %mul.ok\n\n"
        + panic_exit("mul.trap", *first) + "\nmul.ok:\n" + stack_token(DOUBLED)
    ).replace(
        "alloc.ok1:", "alloc.ok1:\n  br i1 %overflow, label %add.trap, label %add.ok\n\n"
        + panic_exit("add.trap", *second) + "\nadd.ok:")


class NativeOwnedIrVerifierTest(unittest.TestCase):
    def test_panic_exits_drop_what_is_live(self):
        verify(with_panics(), "panic-good")

    def test_panic_exit_must_not_leak_reorder_or_repeat(self):
        for forged in (with_panics(first=()), with_panics(second=(DOUBLED,)),
                       with_panics(second=(PREVIOUS, DOUBLED)),
                       with_panics(first=(PREVIOUS, PREVIOUS)),
                       with_panics(first=(DOUBLED, PREVIOUS)),
                       with_panics().replace(PANIC + "\n  ret i64 0", PANIC + "\n  br label %mul.ok")):
            with self.assertRaises(AssertionError):
                verify(forged, "panic-forge")

    def test_panic_exits_do_not_replace_normal_drops(self):
        with self.assertRaises(AssertionError):
            verify(with_panics().replace(call(DROP, PREVIOUS) + "\n  ret i64 3", "  ret i64 3"), "forge")

    def test_exact_lifo_owned_ir(self):
        verify(good(), "native-owner-good")

    def test_failed_allocation_drops_only_earlier_tokens(self):
        for forged in (good(first_denied=(PREVIOUS,)), good(second_denied=()),
                       good(second_denied=(DOUBLED, PREVIOUS)),
                       good().replace(panic_exit("alloc.denied1", PREVIOUS), "")):
            self.assertNotEqual(good(), forged)
            with self.assertRaises(AssertionError):
                verify(forged, "allocation-forge")

    def test_allocation_result_must_select_its_failure_exit(self):
        for branch in (FIRST_BRANCH, SECOND_BRANCH):
            test, jump = branch.split("\n")
            ok, denied = jump.split("label %")[1].rstrip(", "), jump.split("label %")[2]
            for wrong in (f"  br label %{ok}",
                          branch.replace("icmp ne", "icmp eq"),
                          branch.replace("status, 0", "status, 1"),
                          test + "\n" + jump.replace(".issued", ".other"),
                          test + "\n" + jump.replace(ok, "swap", 1).replace(denied, ok).replace("swap", denied),
                          branch.replace(f"label %{denied}", "label %" +
                                         ("alloc.denied1" if denied == "alloc.denied" else "alloc.denied"))):
                forged = good().replace(branch, wrong)
                self.assertNotEqual(good(), forged)
                with self.assertRaises(AssertionError, msg=wrong):
                    verify(forged, "ignored-result-forge")

    def test_incidental_i64_3_does_not_prove_owner_tokens(self):
        with self.assertRaises(AssertionError):
            verify("define i64 @f(){\n  ret i64 3\n}", "forge")

    def test_wrong_stack_reserve_is_denied(self):
        with self.assertRaises(AssertionError):
            verify(good().replace("alloca [3 x i64]", "alloca [2 x i64]"), "forge")

    def test_missing_native_constructor_is_denied(self):
        with self.assertRaises(AssertionError):
            verify(good().replace(call(NEW, PREVIOUS), ""), "forge")

    def test_missing_native_drop_is_denied(self):
        with self.assertRaises(AssertionError):
            verify(good().replace(call(DROP, DOUBLED), ""), "forge")

    def test_repeated_native_drop_is_denied(self):
        with self.assertRaises(AssertionError):
            verify(good().replace(call(DROP, DOUBLED), call(DROP, DOUBLED) + "\n" + call(DROP, DOUBLED)), "forge")

    def test_drop_order_must_be_lifo(self):
        with self.assertRaises(AssertionError):
            verify(good().replace(call(DROP, DOUBLED) + "\n" + call(DROP, PREVIOUS),
                                  call(DROP, PREVIOUS) + "\n" + call(DROP, DOUBLED)), "forge")

    def test_wrong_drop_token_pointer_is_denied(self):
        with self.assertRaises(AssertionError):
            verify(good().replace(call(DROP, PREVIOUS), call(DROP, "%foreign.token")), "forge")

    def test_comment_only_call_is_denied(self):
        forged = good().replace(call(DROP, DOUBLED), "  ; " + call(DROP, DOUBLED).strip())
        with self.assertRaises(AssertionError):
            verify(forged, "forge")

    def test_non_owned_three_word_stack_slot_is_denied(self):
        with self.assertRaises(AssertionError):
            verify(good().replace("previous.actor.owned.token", "anonymous.unowned.slot"), "forge")

    def test_drop_before_constructor_is_denied(self):
        altered = good().replace(call(NEW, DOUBLED), "<new>").replace(
            call(DROP, DOUBLED), call(NEW, DOUBLED)).replace("<new>", call(DROP, DOUBLED))
        with self.assertRaises(AssertionError):
            verify(altered, "premature-free")

    def test_cross_function_token_replay_is_denied(self):
        altered = good().replace(
            call(DROP, PREVIOUS) + "\n  ret i64 3",
            "}\ndefine void @not_actor(ptr %heap) {\nentry:\n" +
            call(DROP, PREVIOUS) + "\n  ret i64 3")
        with self.assertRaises(AssertionError):
            verify(altered, "cross-function-drop")

    def test_duplicate_allocation_without_constructor_is_denied(self):
        altered = good().replace(
            stack_token(DOUBLED),
            stack_token(DOUBLED) + "\n" + stack_token("%phantom.actor.owned.token"))
        with self.assertRaises(AssertionError):
            verify(altered, "phantom")

    def test_duplicate_constructor_is_denied(self):
        with self.assertRaises(AssertionError):
            verify(good().replace(call(NEW, PREVIOUS), call(NEW, PREVIOUS) + "\n" + call(NEW, PREVIOUS)), "forge")


if __name__ == "__main__":
    unittest.main()

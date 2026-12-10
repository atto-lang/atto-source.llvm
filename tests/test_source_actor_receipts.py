#!/usr/bin/env python3
"""Source-free hostile-receipt parser tests; not native actor execution."""
import importlib.util
import itertools
import pathlib
import unittest

harness_path = pathlib.Path(__file__).with_name("source_actor_e2e.py")
spec = importlib.util.spec_from_file_location("source_actor_e2e", harness_path)
assert spec and spec.loader
source_actor_e2e = importlib.util.module_from_spec(spec)
spec.loader.exec_module(source_actor_e2e)
parse = source_actor_e2e.parse_actor_receipt
tenant_path = pathlib.Path(__file__).with_name("atto_actor_tenant_e2e.py")
tenant_spec = importlib.util.spec_from_file_location("atto_actor_tenant_e2e", tenant_path)
assert tenant_spec and tenant_spec.loader
tenant = importlib.util.module_from_spec(tenant_spec)
tenant_spec.loader.exec_module(tenant)


class ActorHeapPrefixOracleTest(unittest.TestCase):
    def test_independent_heap_prefixes(self):
        # Hand-calculated from total = 2 * (total + message), with
        # interleaved actor inputs 1..4 and 5..8. Include partial STOPs.
        for actor, expected in enumerate(((0, 2, 8, 22, 52),
                                          (0, 10, 32, 78, 172))):
            for processed, last in enumerate(expected):
                with self.subTest(actor=actor, processed=processed):
                    self.assertEqual(last, source_actor_e2e.expected_prefix_last(
                        "source-actor-two-owned-heaps.ores", actor, processed))

    def test_existing_fixture_prefixes_are_preserved(self):
        cases = (
            ("source-actor-scoped-owned-i64.ores", 0, 8, 1004),
            ("source-actor-fifo-ten.ores", 0, 10, 2853116705),
            ("source-actor-interleaved-stop.ores", 0, 1, 1),
            ("source-actor-interleaved-stop.ores", 1, 2, 7),
            ("source-actor-send.ores", 0, 2, 3),
        )
        for name, actor, processed, last in cases:
            with self.subTest(name=name, actor=actor):
                self.assertEqual(last, source_actor_e2e.expected_prefix_last(
                    name, actor, processed))


class ActorReceiptParserTest(unittest.TestCase):
    def setUp(self):
        self.good = (
            "SOURCE_ACTOR_SPAWN_STOP_VERIFIED constructor_on_worker=1 "
            "released=1 ready=1 accepted=4 processed=4 abandoned=0 last=52 "
            "successful=4 failed=0 failure_code=0"
        )

    def test_exact_native_receipt(self):
        self.assertEqual(
            {
                "constructor_on_worker": 1,
                "released": 1,
                "ready": 1,
                "accepted": 4,
                "processed": 4,
                "abandoned": 0,
                "last": 52,
                "successful": 4,
                "failed": 0,
                "failure_code": 0,
            },
            parse(self.good),
        )

    def test_failed_startup_readiness_is_a_valid_receipt_value(self):
        self.assertEqual(0, parse(self.good.replace("ready=1", "ready=0"))["ready"])

    def test_invalid_readiness_is_denied(self):
        with self.assertRaises(AssertionError):
            parse(self.good.replace("ready=1", "ready=2"))

    def test_negative_result_is_supported(self):
        self.assertEqual(-172, parse(self.good.replace("last=52", "last=-172"))["last"])

    def test_delivery_count_prefix_does_not_pass(self):
        with self.assertRaises(AssertionError):
            parse(self.good.replace("processed=4", "processed=40"))

    def test_release_flag_prefix_is_denied(self):
        with self.assertRaises(AssertionError):
            parse(self.good.replace("released=1", "released=10"))

    def test_duplicate_field_is_denied(self):
        with self.assertRaises(AssertionError):
            parse(self.good + " processed=4")

    def test_unknown_field_is_denied(self):
        with self.assertRaises(AssertionError):
            parse(self.good + " injected=1")

    def test_missing_field_is_denied(self):
        with self.assertRaises(AssertionError):
            parse(self.good.replace(" abandoned=0", ""))

    def test_non_decimal_count_is_denied(self):
        for value in ("4junk", "4.0", "+4", "", "４", "٤"):
            with self.subTest(value=value), self.assertRaises(AssertionError):
                parse(self.good.replace("processed=4", "processed=" + value))

    def test_failed_receive_fields_are_required_and_unique(self):
        for field, value in (("successful", "4"), ("failed", "0"), ("failure_code", "0")):
            with self.subTest(field=field):
                with self.assertRaises(AssertionError):
                    parse(self.good.replace(f" {field}={value}", ""))
                with self.assertRaises(AssertionError):
                    parse(self.good + f" {field}={value}")

    def test_failed_receive_fields_are_unsigned_ascii_decimal(self):
        for field, value in (("successful", "4"), ("failed", "0"), ("failure_code", "0")):
            for invalid in ("-1", "+1", "1junk", "４", ""):
                with self.subTest(field=field, invalid=invalid), self.assertRaises(AssertionError):
                    parse(self.good.replace(f"{field}={value}", f"{field}={invalid}"))

    def test_typed_failure_receipt_is_supported(self):
        receipt = parse(self.good.replace(
            "successful=4 failed=0 failure_code=0",
            "successful=3 failed=1 failure_code=2"))
        self.assertEqual((3, 1, 2),
                         (receipt["successful"], receipt["failed"], receipt["failure_code"]))

    def test_accounting_partition_and_machine_width(self):
        def receipt(a, p, b, s, f, c, last=0):
            return (
                "SOURCE_ACTOR_SPAWN_STOP_VERIFIED constructor_on_worker=1 "
                f"released=1 ready=1 accepted={a} processed={p} abandoned={b} "
                f"last={last} successful={s} failed={f} failure_code={c}"
            )

        # Independently enumerate valid leaf partitions of accepted work.
        allowed = {
            (s + f + b, s + f, b, s, f, c)
            for s, f, b in itertools.product(range(5), repeat=3)
            for c in range(3) if s + f + b <= 4 and (c == 0 or f > 0)
        }
        u, lo, hi = (1 << 64) - 1, -(1 << 63), (1 << 63) - 1
        boundary = (
            (receipt(u, u, 0, u, 0, 0, lo), True),
            (receipt(u, 0, u, 0, 0, 0, hi), True),
            (receipt(u, u, 0, 0, u, u), True),
            (receipt(u + 1, u + 1, 0, u + 1, 0, 0), False),
            (receipt(1, 1, 0, 1, 0, 0, lo - 1), False),
            (receipt(1, 1, 0, 1, 0, 0, hi + 1), False),
            (receipt(1, 1, 0, 0, 1, u + 1), False),
        )
        for parser in (parse, tenant.actor_receipt):
            valid = invalid = 0
            for values in itertools.product(*([range(5)] * 5), range(3)):
                if values in allowed:
                    parser(receipt(*values))
                    valid += 1
                else:
                    with self.assertRaises(AssertionError):
                        parser(receipt(*values))
                    invalid += 1
            self.assertEqual((75, 9300), (valid, invalid))
            for line, expected in boundary:
                if expected:
                    parser(line)
                else:
                    with self.assertRaises(AssertionError):
                        parser(line)

    def test_wrong_marker_is_denied(self):
        with self.assertRaises(AssertionError):
            parse("OTHER_MARKER " + self.good)


if __name__ == "__main__":
    unittest.main()

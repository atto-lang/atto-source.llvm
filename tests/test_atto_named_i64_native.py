import unittest
from pathlib import Path
import tempfile

from atto_named_i64_native import load_cases


class SharedNamedI64Test(unittest.TestCase):
    def test_inventory(self):
        cases = load_cases()
        self.assertEqual(len(cases), 288)
        self.assertEqual(len({case[0] for case in cases}), 288)
        self.assertEqual(sum(case[2] == "division_by_zero" for case in cases), 24)
        self.assertEqual(cases[0][2], "0")
        self.assertEqual(cases[1][2], "0")

    def test_tampered_corpus_denied(self):
        with tempfile.TemporaryDirectory() as directory:
            bad = Path(directory) / "corpus.tsv"
            bad.write_text("invalid\n", encoding="ascii")
            with self.assertRaisesRegex(RuntimeError, "unreviewed shared corpus"):
                load_cases(bad)

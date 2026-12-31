#!/usr/bin/env python3
"""The Cranelift copy check accepts the recorded copies and nothing else."""
import contextlib
import importlib.util
import io
import json
from pathlib import Path
import shutil
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
TOOL = ROOT / "frontend/nominal_shared/tools/check_upstream_delta.py"


def run(root):
    spec = importlib.util.spec_from_file_location("upstream_delta", TOOL)
    tool = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(tool)
    tool.ROOT, tool.CRATE = root, root / "frontend/nominal_shared"
    tool.DELTA = tool.CRATE / "upstream-delta"
    errors = io.StringIO()
    with contextlib.redirect_stderr(errors), contextlib.redirect_stdout(io.StringIO()):
        return tool.check(), errors.getvalue()


class UpstreamDelta(unittest.TestCase):
    def setUp(self):
        self.root = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.root)
        shutil.copytree(ROOT / "frontend/nominal_shared", self.root / "frontend/nominal_shared",
                        ignore=shutil.ignore_patterns("target"))
        (self.root / "src").mkdir()
        for source in (ROOT / "src").glob("nominal_*.rs"):
            shutil.copy(source, self.root / "src")

    def edit(self, path, old, new):
        path = self.root / path
        text = path.read_text()
        self.assertIn(old, text)
        path.write_text(text.replace(old, new, 1))

    def test_recorded_copies_match(self):
        self.assertEqual(run(self.root), (0, ""))

    def test_unrecorded_edit_is_rejected(self):
        for path in ("src/nominal_http_program.rs", "frontend/nominal_shared/src/frontend/nominal_nio.rs"):
            with self.subTest(path):
                self.edit(path, "use ", "\nuse ")
                code, errors = run(self.root)
                self.assertEqual(code, 1)
                self.assertIn(path, errors)

    def test_edit_inside_a_recorded_difference_is_rejected(self):
        self.edit("src/nominal_native.rs", "const ARRAY_SLOT_BITS: i64 = 17;", "const ARRAY_SLOT_BITS: i64 = 18;")
        code, errors = run(self.root)
        self.assertEqual(code, 1)
        self.assertIn("src/nominal_native.rs", errors)

    def test_documents_must_name_the_pinned_commit(self):
        manifest = json.loads((self.root / "frontend/nominal_shared/upstream-delta/manifest.json").read_text())
        self.edit("frontend/nominal_shared/LLVM_GRAPH.md", manifest["commit"], "0" * 40)
        code, errors = run(self.root)
        self.assertEqual(code, 1)
        self.assertIn("LLVM_GRAPH.md", errors)


if __name__ == "__main__":
    unittest.main()

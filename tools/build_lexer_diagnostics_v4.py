"""Build a standalone probe from the exact native lexer block, without LLVM IR dependencies."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

here = Path(__file__).resolve().parent
frontend = here.parent/'src/main/cpp/oreslang/frontend'
source = (frontend/'Parser.cpp').read_bytes()
begin = b'enum class Kind { Identifier, Integer, String, Template, PipeString, Symbol, End };'
end = b'std::unique_ptr<Expression> make_expression('
if source.count(begin) != 1 or source.count(end) != 1:
    raise SystemExit('native lexer boundaries changed')
block = source[source.index(begin):source.index(end)]
if block.count(b'class Lexer {') != 1 or not block.rstrip().endswith(b'};'):
    raise SystemExit('native lexer block changed')
with tempfile.TemporaryDirectory() as tmp:
    (Path(tmp)/'lexer.inc').write_bytes(block)
    subprocess.run([os.environ.get('CXX','c++'), '-std=c++20', '-I', tmp, '-I', frontend,
                    here/'lexer_diagnostics_v4.cpp', '-lcrypto', '-o', sys.argv[1]], check=True)

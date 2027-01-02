"""Check actual LLVM modules and their linked signed results on Linux."""
from pathlib import Path
import os
import subprocess
import sys
import tempfile


def run(*cmd, status=0):
    p = subprocess.run(cmd, capture_output=True, text=True, timeout=30)
    if p.returncode != status:
        raise ValueError((cmd, status, p.returncode, p.stdout[:400], p.stderr[:400]))
    return p


def qualify(compiler, fixtures):
    sys.path.insert(0, str(fixtures))
    from qualify_structs import cases
    suite = list(cases())
    if len(suite) != 128 or len({key for key, _, _ in suite}) != 128:
        raise ValueError('missing or duplicate fixtures')
    for name, op, arg, want in [('add', '+1', '9223372036854775807', None),
                                ('subtract', '-1', '-9223372036854775808', None),
                                ('multiply', '*2', '9223372036854775807', None),
                                ('signed', '-1', '-5000000000', -5000000001)]:
        source = ('define struct A {int n;} with {constructor(int x){self.n=x' + op +
                  ';}} fnc main():int{const A a=A::make(' + arg + ');return a.n;}')
        suite.append((name, source.encode(), want))
    for flag, want in [('true',42), ('false',None)]:
        source = ('define struct A {int n;} with {constructor(bool x){if(x){self.n=42;}'
                  'else{self.n=9223372036854775807+1;}}} fnc main():int{const A a=A::make('
                  + flag + ');return a.n;}')
        suite.append(('branch/'+flag,source.encode(),want))

    clang = os.environ.get('CLANG', 'clang')
    opt = os.environ.get('OPT', 'opt')
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        host = root/'host.c'
        host.write_text('#include <stdint.h>\n#include <stdlib.h>\n#include <stdio.h>\n'
                        'extern int64_t atto_guest_main(void);\n'
                        '_Noreturn void atto_panic(int32_t code){_Exit(code==1?73:74);}\n'
                        'int main(void){printf("%lld\\n",(long long)atto_guest_main());}\n')
        run(clang, '-c', host, '-o', root/'host.o')
        passed = denied = traps = 0
        for i, (key, source, expected) in enumerate(suite):
            src, ir = root/f'{i}.atto', root/f'{i}.ll'
            src.write_bytes(source)
            reject = isinstance(expected, str)
            command = [compiler,'--emit=struct-llvm-ir',src,'-o',ir]
            result = run(*command, status=1 if reject else 0)
            if reject:
                if ir.exists() or ir.is_symlink() or result.stdout or expected + ':' not in result.stderr:
                    raise ValueError((key, expected, result.stderr))
                denied += 1
                continue
            if 'define i64 @atto_guest_main()' not in ir.read_text():
                raise ValueError((key, 'missing guest entry'))
            if passed == 0:
                before = ir.read_bytes()
                run(*command, status=2)
                if ir.read_bytes() != before:
                    raise ValueError('existing artifact overwritten')
            src.unlink()
            run(opt, '-passes=verify', '-disable-output', ir)
            for level in ['-O0','-O2']:
                exe = root/f'guest-{i}-{level}'
                run(clang, level, ir, root/'host.o', '-o', exe)
                result = run(exe, status=73 if expected is None else 0)
                if result.stdout != ('' if expected is None else str(expected)+'\n'):
                    raise ValueError((key, expected, result.stdout))
            if expected is None:
                traps += 1
            else:
                passed += 1
        print('LLVM IR O0 and O2', passed, 'full results,', denied, 'diagnostics,', traps, 'checked traps')


if __name__ == '__main__':
    qualify(Path(sys.argv[1]).resolve(strict=True), Path(sys.argv[2]).resolve(strict=True))

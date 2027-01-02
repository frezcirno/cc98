"""Cross-object ABI tests. Link independent callers and callees to expose calling convention bugs."""
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
TR = ROOT / 'translator'
SRC = ROOT / 'test/abi'


def run(*cmd, **kwargs):
    return subprocess.run(cmd, check=True, timeout=20, **kwargs)


def check(tmp, target, gcc, emulator):
    for level in ('-O0', '-O1', '-O2', '-O3'):
        for part in ('caller', 'callee'):
            src = SRC / (part + '.c')
            asm = tmp / (part + '.s')
            run(gcc, level, '-c', src, '-o', tmp / (part + '.gcc.o'))
            flags = [TR, '--target=' + target, level, '--preprocess', '--nostdinc', '-I', ROOT / 'include']
            run(*flags, src, '-o', asm)
            run(gcc, '-c', asm, '-o', tmp / (part + '.cc98.o'))
            if part == 'callee':
                ir = subprocess.check_output([*flags, '--emit-ir', src], text=True)
                for fn, op in [('read_twice', 'load'), ('write_twice', 'store')]:
                    body = ir.split('@' + fn + '(')[1].split('}')[0]
                    if body.count(op + ' volatile') != 2:
                        raise RuntimeError(f'{target} {level} {fn}: missing volatile accesses')
                if level in ('-O2', '-O3'):
                    body = ir.split('@inline_volatile(')[1].split('}')[0]
                    if body.count('load volatile') != 2 or body.count('store volatile') != 2:
                        raise RuntimeError(f'{target} {level}: volatile accesses lost in inline')
        for caller, callee in [('gcc', 'cc98'), ('cc98', 'gcc'), ('cc98', 'cc98')]:
            exe = tmp / 'check'
            run(gcc, '-static' if emulator else '-no-pie', tmp / f'caller.{caller}.o',
                tmp / f'callee.{callee}.o', '-o', exe)
            print(f'{target} {level} {caller} -> {callee}', flush=True)
            run(*emulator, exe)


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as tmp:
        check(Path(tmp), 'x86_64', 'gcc', [])
        if shutil.which('riscv64-linux-gnu-gcc') and shutil.which('qemu-riscv64'):
            check(Path(tmp), 'rv64', 'riscv64-linux-gnu-gcc', ['qemu-riscv64'])
        else:
            print('RV64 ABI tests skipped (requires cross GCC and QEMU)')

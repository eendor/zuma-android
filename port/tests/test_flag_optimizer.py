import sys
import unittest
import shutil
import subprocess
import tempfile
from pathlib import Path
from types import SimpleNamespace
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'recomp'))
from recompile import _flag_effect, drop_dead_flag_stores
from emit import Emitter


def flags(op='FLAGS_SUB'):
    return [f'cpu->flags_{name} = {value};' for name, value in zip(
        ('a', 'b', 'res', 'op', 'size', 'aux'),
        ('t1', 't2', 't3', op, '4', '0'))]


class FlagOptimizerTests(unittest.TestCase):
    def test_zero_shift_preserves_previous_flags(self):
        shift = ['uint32_t count = cpu->ecx & 31u;', 'if (count != 0) {']
        shift += ['  ' + s for s in flags('FLAGS_SHR')] + ['}']
        self.assertEqual(_flag_effect(shift), 'barrier')
        decoded = [(0x1000, SimpleNamespace(mnemonic='cmp', size=2), flags(), 'cmp'),
                   (0x1002, SimpleNamespace(mnemonic='shr', size=2), shift, 'shr'),
                   (0x1004, SimpleNamespace(mnemonic='je', size=2), ['if (recomp_flag_zf(cpu)) goto L_1008;'], 'je')]
        self.assertEqual(drop_dead_flag_stores(decoded), 0)
        self.assertEqual(decoded[0][2], flags())

    def test_unconditional_overwrite_still_optimized(self):
        decoded = [(0x1000, SimpleNamespace(mnemonic='cmp', size=2), flags(), 'cmp'),
                   (0x1002, SimpleNamespace(mnemonic='test', size=2), flags('FLAGS_LOGIC'), 'test')]
        self.assertEqual(drop_dead_flag_stores(decoded), 1)
        self.assertEqual(decoded[0][2], [])

    @unittest.skipUnless(shutil.which('gcc'), 'native C compiler unavailable')
    def test_emitted_x86_cmp_shift_sete(self):
        # CMP EAX, EBX; SHR EDX, CL; SETE AL. For CL=0 or 32,
        # x86 must preserve CMP flags, including ZF. Execute the actual lifted C.
        pe = SimpleNamespace(OPTIONAL_HEADER=SimpleNamespace(ImageBase=0x400000), sections=[])
        emitter = Emitter(dict(functions=[], imports=[], switches=[]), pe)
        emitter.begin_function()
        decoded = [(i.address, i, emitter.translate(i, 0x1000), i.mnemonic)
                   for i in emitter.md.disasm(bytes.fromhex('39 d8 d3 ea 0f 94 c0'), 0x1000)]
        self.assertEqual(len(decoded), 3)
        drop_dead_flag_stores(decoded)
        body = '\n'.join(line for _, _, lines, _ in decoded for line in lines)
        source = '#include "x86_state.h"\n#include <assert.h>\n' + \
            'static void run(Cpu *cpu) {\n' + body + '\n}\n' + \
            'int main(void) {\n' + \
            'Cpu a = {.eax=7,.ebx=7,.edx=8,.ecx=0}; run(&a); assert((a.eax&255)==1 && a.edx==8);\n' + \
            'Cpu b = {.eax=7,.ebx=7,.edx=8,.ecx=32}; run(&b); assert((b.eax&255)==1 && b.edx==8);\n' + \
            'Cpu c = {.eax=7,.ebx=7,.edx=8,.ecx=1}; run(&c); assert((c.eax&255)==0 && c.edx==4);\n' + \
            'Cpu d = {.eax=7,.ebx=8,.edx=8,.ecx=0}; run(&d); assert((d.eax&255)==0 && d.edx==8);\n' + \
            'return 0;}\n'
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / 'shift.c'; exe = Path(tmp) / 'shift.exe'
            src.write_text(source)
            runtime = Path(__file__).resolve().parents[1] / 'recomp' / 'runtime'
            subprocess.run([shutil.which('gcc'), '-std=c11', '-O2', '-I', str(runtime), str(src), '-o', str(exe)], check=True)
            subprocess.run([str(exe)], check=True)


if __name__ == '__main__':
    unittest.main()
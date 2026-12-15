import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace

ROOT = Path(__file__).resolve().parents[1]
RUNTIME = ROOT / 'recomp' / 'runtime'
sys.path.insert(0, str(ROOT / 'recomp'))
from emit import Emitter


@unittest.skipUnless(shutil.which('gcc'), 'native C compiler unavailable')
class RuntimeCorrectnessTests(unittest.TestCase):
    def compile_run(self, source, extra=()):
        with tempfile.TemporaryDirectory() as folder:
            tmp = Path(folder)
            for h in ('recomp_functions.h', 'recomp_imports.h'):
                (tmp / h).write_text('')
            c = tmp / 'test.c'; exe = tmp / 'test.exe'
            c.write_text(source)
            subprocess.run([shutil.which('gcc'), '-std=c11', '-O2', '-I', str(tmp), '-I', str(RUNTIME), str(c), str(RUNTIME / 'x86_flags.c'), *map(str, extra), '-o', str(exe)], check=True)
            subprocess.run([str(exe)], check=True)

    def translated(self, name, hexcode):
        pe = SimpleNamespace(OPTIONAL_HEADER=SimpleNamespace(ImageBase=0x400000), sections=[])
        e = Emitter(dict(functions=[], imports=[], switches=[]), pe)
        e.begin_function()
        ops = list(e.md.disasm(bytes.fromhex(hexcode), 0x1000))
        self.assertTrue(ops)
        return 'static void ' + name + '(Cpu *cpu) {\n' + '\n'.join(s for i in ops for s in e.translate(i, 0x1000)) + '\n}\n'

    def test_rotate_bit_and_simd(self):
        source = '#include "x86_state.h"\n#include <assert.h>\n#include <math.h>\n'
        source += self.translated('rol', 'd1 c0') # ROL EAX,1
        source += self.translated('rcr', 'd1 d8') # RCR EAX,1
        source += self.translated('bt', '0f a3 d8') # BT EAX,EBX
        source += self.translated('shuffle', '66 0f c6 c0 01') # SHUFPD XMM0,XMM0,1
        source += self.translated('convert', 'f2 0f 2c c0') # CVTTSD2SI EAX,XMM0
        source += r'''
int main(void) {
    Cpu c = {.eax=0x80000000u,.flags_op=FLAGS_SUB,.flags_size=4,.flags_res=0};
    rol(&c); assert(c.eax==1 && recomp_flag_cf(&c) && recomp_flag_of(&c) && recomp_flag_zf(&c));
    rcr(&c); assert(c.eax==0x80000000u && recomp_flag_cf(&c) && recomp_flag_of(&c) && recomp_flag_zf(&c));
    c.flags_op=FLAGS_SUB; c.flags_size=4; c.flags_res=0; c.ebx=31; bt(&c); assert(recomp_flag_cf(&c) && recomp_flag_zf(&c));
    c.xmm[0].u64[0]=1; c.xmm[0].u64[1]=2; shuffle(&c); assert(c.xmm[0].u64[0]==2 && c.xmm[0].u64[1]==1);
    c.xmm[0].f64[0]=INFINITY; convert(&c); assert(c.eax==0x80000000u);
    c.xmm[0].f64[0]=NAN; convert(&c); assert(c.eax==0x80000000u);
    c.xmm[0].f64[0]=-123.75; convert(&c); assert(c.eax==(uint32_t)-123);
    return 0;
}'''
        self.compile_run(source)

    def test_lcmapstring_six_arguments(self):
        self.compile_run(r'''
#include "win32_abi.h"
#include <assert.h>
#include <ctype.h>
#include <string.h>
static uint8_t memory[4096];
static uint32_t error;
bool recomp_trace_imports;
uint32_t recomp_import_enter(const char *name,const Cpu *cpu){return 0;}
void recomp_import_leave(uint32_t seq,uint32_t result){}
void win32_set_last_error(uint32_t value){error=value;}
uint32_t recomp_call_guest(Cpu *cpu,uint32_t target,unsigned argc,const uint32_t *args){return 0;}
uint16_t win32_nls_mask(uint16_t unit,unsigned column){return 0;}
const uint16_t *win32_nls_locale_info(uint32_t type,int invariant){return 0;}
uint32_t win32_nls_case(uint32_t cp,int upper){return upper?toupper((int)cp):tolower((int)cp);}
void imp_kernel32__LCMapStringW(Cpu *cpu);
void imp_kernel32__LCMapStringEx(Cpu *cpu);
int main(void){
    recomp_mem_base=memory; Cpu c={.esp=128};
    uint32_t args[]={0,0x409,0x200,512,2,768,2,0x11223344,0x55667788,0x99aabbcc};
    memcpy(memory+128,args,sizeof(args)); recomp_write16(512,'a'); recomp_write16(514,'z');
    imp_kernel32__LCMapStringW(&c);
    assert(c.eax==2 && c.esp==156 && error==0);
    assert(recomp_read16(768)=='A' && recomp_read16(770)=='Z');
    c.esp=128; recomp_write32(132,0); imp_kernel32__LCMapStringEx(&c);
    assert(c.eax==0 && c.esp==168 && error==87);
    return 0;
}''', [RUNTIME / 'win32_nls.c'])

if __name__ == '__main__':
    unittest.main()

"""Recover verified standalone routines missed by the Revenge IDA export."""
import json
from collections import Counter
from pathlib import Path
import pefile
from recompile import Recompiler

work = Path(__file__).resolve().parents[1] / 'work' / 'zr'
path = work / 'zuma.json'
image = json.loads(path.read_text(encoding='utf-8'))
pe = pefile.PE(str(work / 'Zuma.exe'))
assert pe.OPTIONAL_HEADER.AddressOfEntryPoint == 0x4d1883
functions = image['functions']
added = []
for start, end, tail, purged in [(0x68fed0, 0x690129, b'\xc2\x0c\x00', 12),
                                  (0x8d0c57, 0x8d0cca, b'\xe8\x4c\xff\xff\xff', 4)]:
    if any(fn['ea'] == start for fn in functions):
        continue
    assert not any(c['start'] < end and start < c['end'] for fn in functions for c in fn['chunks'])
    assert pe.get_data(end - 0x400000 - len(tail), len(tail)) == tail
    fn = dict(ea=start, end=end, name=f'sub_{start:X}', demangled='',
              chunks=[dict(start=start, end=end)], size=end-start, noreturn=False,
              thunk=False, library=False, frame_size=0, purged=purged)
    functions.append(fn)
    added.append(fn)

if added:
    rc = Recompiler(image, pe)
    rc.import_uses = Counter()
    rc.mid_entries, rc.emitted_entries, rc.dropped_entries = {}, {}, []
    rc.eh_frames, rc.eh_resume_sites = {}, set()
    for fn in added:
        source, lifted, failed = rc.emit_function(fn)
        if failed:
            raise RuntimeError(rc.unsupported)
        print(hex(fn['ea']), lifted, 'instructions')
        out = work / 'src' / f"extra_{fn['ea']:08x}.c"
        out.write_text('#include "recomp_runtime.h"\n' + source, encoding='utf-8')
    tmp = path.with_suffix('.new')
    tmp.write_text(json.dumps(image), encoding='utf-8')
    tmp.replace(path)

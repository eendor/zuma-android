"""Stage Revenge's supplied PopCap archive for the Android asset reader."""
from pathlib import Path, PureWindowsPath
import sys
import struct
from concurrent.futures import ThreadPoolExecutor
from hashlib import sha256
from io import BytesIO
from PIL import Image
import shutil
from tempfile import NamedTemporaryFile


def stage(source, root):
    data = source.read_bytes().translate(bytes(i ^ 0xf7 for i in range(256)))
    if struct.unpack_from('<II', data) != (0xbac04ac0, 0):
        raise ValueError('Unexpected PAK header')
    cursor = 8
    entries = {}
    while data[cursor] != 0x80:
        flags, length = data[cursor:cursor+2]
        cursor += 2
        path = PureWindowsPath(data[cursor:cursor+length].decode('cp1252'))
        if flags or not path.parts or path.anchor or '..' in path.parts or ':' in str(path):
            raise ValueError(f'Invalid entry {path}')
        cursor += length
        size, = struct.unpack_from('<I', data, cursor)
        cursor += 12
        entries[path.as_posix()] = size
    cursor += 1
    if cursor + sum(entries.values()) != len(data):
        raise ValueError('Archive size mismatch')
    cache = root.parents[2] / 'png-cache'
    cache.mkdir(exist_ok=True)
    def decode(job):
        name, blob = job
        cached = cache / (sha256(blob).hexdigest() + '.png')
        if not cached.exists():
            with Image.open(BytesIO(blob)) as image:
                encoded = BytesIO()
                image.save(encoded, 'PNG', compress_level=1)
                with NamedTemporaryFile(dir=cache, delete=False) as tmp:
                    tmp.write(encoded.getvalue())
                Path(tmp.name).replace(cached)
        shutil.copyfile(cached, root / name)
        return name
    jobs = {}
    for name, size in entries.items():
        target = root / name
        if not target.exists():
            target.parent.mkdir(parents=True, exist_ok=True)
            blob = memoryview(data)[cursor:cursor+size]
            if name.lower().endswith('.jp2'):
                png = name[:-4] + '.png'
                if png not in entries and not (root / png).exists():
                    jobs[png] = blob
            else:
                target.write_bytes(blob)
                print(name)
        cursor += size
    with ThreadPoolExecutor(max_workers=6) as pool:
        for name in pool.map(decode, jobs.items()):
            print(name)


if __name__ == '__main__':
    stage(Path(sys.argv[1]), Path(sys.argv[2]))

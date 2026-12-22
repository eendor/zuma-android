import importlib.util
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest

spec = importlib.util.spec_from_file_location(
    'stage_pak', Path(__file__).resolve().parents[1] / 'tools' / 'stage_pak.py')
stage_pak = importlib.util.module_from_spec(spec)
spec.loader.exec_module(stage_pak)


class CurveTests(unittest.TestCase):
    def test_bare_tracks_in_both_difficulties(self):
        with TemporaryDirectory() as folder:
            root = Path(folder)
            (root / 'levels.xml').write_text(
                r'<Level curve1="Jungle1\Jungle1"/><Level curve1="village1"/>')
            (root / 'levels_hard.xml').write_text(
                '<Level curve1="Village1" curve2="Village6-2"/>')
            originals = {}
            for level, stem in [('Village1', 'Village1'), ('Village6', 'Village6-2')]:
                (root / level).mkdir()
                for suffix in ('.dat', '_hard.dat'):
                    name = stem + suffix
                    originals[root / name] = name.encode()
                    (root / level / name).write_bytes(name.encode())
            staged = list(stage_pak.curve_aliases(root))
            self.assertCountEqual(staged, originals.keys())
            self.assertEqual({p: p.read_bytes() for p in staged}, originals)
            self.assertEqual(list(stage_pak.curve_aliases(root)), [])

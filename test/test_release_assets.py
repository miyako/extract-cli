import hashlib
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
from release_assets import ASSETS, verify_assets


class ReleaseAssetsTest(unittest.TestCase):
    def test_exact_variants_and_checksums(self):
        with tempfile.TemporaryDirectory() as temporary:
            dist = Path(temporary) / "dist"
            dist.mkdir()
            for name in ASSETS:
                (dist / name).write_bytes(name.encode())
            result = verify_assets(temporary)
            self.assertEqual(len(result), 7)
            lines = (dist / "SHA256SUMS").read_text().splitlines()
            self.assertEqual(lines, [
                f"{hashlib.sha256(name.encode()).hexdigest()}  {name}"
                for name in ASSETS
            ])

    def test_missing_or_unexpected_variant_is_rejected(self):
        with tempfile.TemporaryDirectory() as temporary:
            dist = Path(temporary) / "dist"
            dist.mkdir()
            for name in ASSETS[:-1]:
                (dist / name).write_bytes(b"binary")
            with self.assertRaises(ValueError):
                verify_assets(temporary)
            (dist / ASSETS[-1]).write_bytes(b"binary")
            (dist / "unexpected").write_bytes(b"binary")
            with self.assertRaises(ValueError):
                verify_assets(temporary)


if __name__ == "__main__":
    unittest.main()

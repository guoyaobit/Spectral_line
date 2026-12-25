"""Verify the display JSON contract against the standalone header exporters."""

import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

from astropy.io import fits


SCRIPTS = Path(__file__).resolve().parents[1] / "scripts"


class ObservationTest(unittest.TestCase):
    def test_headers_follow_images(self):
        with tempfile.TemporaryDirectory() as root:
            obs = Path(root) / "scan001"
            (obs / "GPU0").mkdir(parents=True)
            stem = "29984-30240MHz_sb00_A"
            frame = struct.pack("<8I", 42, 8, 1028, (1 << 31) | (7 << 26), 0, 0, 0, 0)
            for volume in ("0000", "0001"):
                (obs / "GPU0" / f"{stem}_X_{volume}.vdif").write_bytes(frame + bytes([128]) * 8192)

            spectrum = fits.BinTableHDU.from_columns([
                fits.Column(name="CRPIX3", format="D", array=[1, 1]),
                fits.Column(name="CRVAL3", format="D", array=[29984e6, 29984e6]),
                fits.Column(name="CDELT3", format="D", array=[1e6, 1e6]),
                fits.Column(name="DATA", format="4E", array=[[1, 2, 3, 4]] * 2),
            ], name="SINGLE DISH")
            spectrum.header.update(NCHAN=2, NSUBBAND=1, NPOL=2)
            spectrum.writeto(obs / f"{stem}_w0.sdfits")
            fits.BinTableHDU.from_columns([
                fits.Column(name="TIME", format="D", array=[60000, 60001]),
                fits.Column(name="DATA", format="E", array=[1, 2]),
            ], name="CONTINUUM").writeto(obs / "tp.fits")

            def run(script):
                return subprocess.check_output(
                    [sys.executable, str(SCRIPTS / script), "--storage-root", root,
                     "--observation-id", obs.name], text=True, stderr=subprocess.PIPE)

            result = json.loads(run("export_observation.py"))
            self.assertEqual(result, json.loads((obs / "plots/manifest.json").read_bytes()))
            self.assertFalse((obs / "json").exists())
            self.assertEqual(len(list((obs / "plots").glob("*.json"))), 7)
            self.assertFalse(list((obs / "plots").glob("*_0001*.json")))
            self.assertEqual(set(result), {"observation_id", "results"})
            self.assertEqual(result["observation_id"], obs.name)
            self.assertEqual(len(result["results"]), 3)
            self.assertEqual(len(list((obs / "plots").glob("*.png"))), 3)
            for item, kind in zip(result["results"], ("vdif", "sdfits", "continuum")):
                self.assertEqual(set(item), {"source", "image", "header_file"})
                source = obs / item["source"]
                self.assertTrue(source.is_file())
                self.assertEqual(item["header_file"], f"plots/{source.name}.json")
                header = json.loads((obs / item["header_file"]).read_bytes())
                self.assertEqual(header["file"], item["source"])
                records = [json.loads(line) for line in run(f"dump_{kind}_header.py").splitlines()]
                self.assertEqual(len(records), 2 if kind == "vdif" else 1)
                self.assertEqual(header, records[0])
                for record in records:
                    name = Path(record["file"]).name + ".json"
                    self.assertEqual(record, json.loads((obs / "plots" / name).read_bytes()))
                    self.assertFalse((obs / (record["file"] + ".json")).exists())
                image = obs / item["image"]
                self.assertEqual(image.parent, obs / "plots")
                self.assertTrue(image.is_file())
                self.assertEqual(image.stem, Path(header["file"]).stem)
                info = json.loads(image.with_suffix(".json").read_bytes())
                self.assertNotIn("header", info)
                self.assertEqual(info["image"], item["image"])
                self.assertEqual(info["source"], header["file"])
                if kind != "vdif":
                    self.assertEqual(header["row_count"], 2)
                    self.assertEqual(header["row_index"], 0)
                    self.assertNotIn("DATA", header["row_metadata"])

            self.assertFalse((obs / "json").exists())
            self.assertEqual(len(list((obs / "plots").glob("*.json"))), 8)
            if os.name == "posix":
                self.assertEqual((obs / "plots").stat().st_mode & 0o777, 0o755)
                for product in (obs / "plots").iterdir():
                    self.assertEqual(product.stat().st_mode & 0o777, 0o644, product)
            (obs / "GPU1").mkdir()
            duplicate = f"{stem}_X_0000.vdif"
            (obs / "GPU1" / duplicate).write_bytes(frame + bytes([128]) * 8192)
            for script in ("dump_vdif_header.py", "export_observation.py"):
                with self.assertRaises(subprocess.CalledProcessError) as error:
                    run(script)
                self.assertIn(f"duplicate {duplicate}.json", error.exception.stderr)
                self.assertEqual(error.exception.output, "")
            self.assertEqual(result, json.loads((obs / "plots/manifest.json").read_bytes()))
            saved = obs / "plots" / f"{duplicate}.json"
            self.assertEqual(json.loads(saved.read_bytes())["file"], f"GPU0/{duplicate}")

    def test_later_volume_without_first_is_not_exported(self):
        with tempfile.TemporaryDirectory() as root:
            obs = Path(root) / "scan002"
            obs.mkdir()
            (obs / "29984-30240MHz_sb00_AX_part0001.vdif").touch()
            result = subprocess.run(
                [sys.executable, str(SCRIPTS / "export_observation.py"),
                 "--storage-root", root, "--observation-id", obs.name],
                capture_output=True, text=True)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("no VDIF volume 0000", result.stderr)
            self.assertFalse(list(obs.rglob("*.json")))
            self.assertFalse(list(obs.rglob("*.png")))


if __name__ == "__main__":
    unittest.main()

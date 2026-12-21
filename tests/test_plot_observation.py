"""Verify the display JSON contract against the standalone header exporters."""

import json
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
                (obs / "GPU0" / f"{stem}_X_{volume}.vdif").write_bytes(frame + bytes(8192))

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
                     "--observation-id", obs.name], text=True)

            result = json.loads(run("plot_observation.py"))
            self.assertEqual(result, json.loads((obs / "json/manifest.json").read_bytes()))
            self.assertFalse(list((obs / "plots").glob("*.json")))
            self.assertEqual(len(list((obs / "json").glob("*.json"))), 4)
            self.assertFalse(list(obs.rglob("*.vdif.json")))
            for key in ("plots", "metadata", "headers"):
                self.assertEqual(len(result[key]), 3)
            for i, kind in enumerate(("vdif", "sdfits", "continuum")):
                header = result["headers"][i]
                self.assertEqual(header, json.loads(run(f"dump_{kind}_header.py").splitlines()[0]))
                image = obs / result["plots"][i]
                self.assertEqual(image.parent, obs / "plots")
                self.assertEqual(result["metadata"][i], f"json/{image.stem}.json")
                self.assertTrue(image.is_file())
                self.assertEqual(image.stem, Path(header["file"]).stem)
                info = json.loads((obs / result["metadata"][i]).read_bytes())
                self.assertEqual(info["header"], header)
                self.assertEqual(info["source"], header["file"])
                if kind != "vdif":
                    self.assertEqual(header["row_count"], 2)
                    self.assertEqual(header["row_index"], 0)
                    self.assertNotIn("DATA", header["row_metadata"])


if __name__ == "__main__":
    unittest.main()

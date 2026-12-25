import importlib.util
import pathlib
import struct
import sys
import tempfile
import unittest

import numpy as np


sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1] / "scripts"))
try:
    import plot_vdif_spectrum as current
    import plot_baseband_result as display
    import dump_vdif_header as dump
    import plot_old_vdif_spectrum as historical
finally:
    sys.path.pop(0)


def make_header(bits, payload_bytes, frame_number=0, thread_id=7, *, payload_only=False):
    words = [0] * 8
    words[0] = 42
    words[1] = (53 << 24) | frame_number
    # Older recordings exclude the 32-byte header from the frame length.
    frame_bytes = payload_bytes if payload_only else 32 + payload_bytes
    words[2] = (1 << 29) | (frame_bytes // 8)
    words[3] = (1 << 31) | ((bits - 1) << 26) | (thread_id << 16)
    words[4] = 1 << 24
    return struct.pack("<8I", *words)


class VdifSpectrumTest(unittest.TestCase):
    def check_long_integration(self, module, calculate, *, payload_only):
        args = module.build_parser().parse_args(["input.vdif"])
        self.assertEqual(args.nfft, 65536)
        self.assertIsNone(args.max_frames)
        with tempfile.TemporaryDirectory() as directory:
            path = pathlib.Path(directory) / "input.vdif"
            with path.open("wb") as stream:
                for frame in range(3073):
                    stream.write(make_header(8, 128, frame, payload_only=payload_only))
                    stream.write(bytes(128))
            result = calculate([path])
        self.assertEqual(result.stats.frames_used, 3073)
        self.assertEqual(result.averages, 3)

    def test_default_integration_reads_past_2048_frames(self):
        self.check_long_integration(current, current.calculate_spectrum, payload_only=False)

    def test_old_integration_reads_past_2048_frames(self):
        self.check_long_integration(historical, historical.calculate_old_spectrum, payload_only=True)

    def test_decode_known_packed_values(self):
        for bits, standard, old, expected in (
            (8, "7f00ff80", "ff807f00", [-1 - 128j, 127 + 0j]),
            (4, "01af", "8927", [-7 - 8j, 7 + 2j]),
            (2, "b1", "1b", [-1 - 2j, 1 + 0j]),
        ):
            for reader in (current, display):
                decode = reader.decode_complex_payload
                np.testing.assert_array_equal(decode(bytes.fromhex(standard), bits), expected)
                np.testing.assert_array_equal(
                    decode(bytes.fromhex(old), bits, legacy_7mm=True), expected)

    def test_header_fields(self):
        header = current.parse_vdif_header(make_header(4, 4096, 123, 31))
        self.assertEqual(header.bits_per_sample, 4)
        self.assertEqual(header.frame_number, 123)
        self.assertEqual(header.thread_id, 31)
        self.assertEqual(header.frame_bytes, 4128)
        self.assertTrue(header.complex_data)

    def test_standard_word0_flag_positions(self):
        invalid_words = list(struct.unpack("<8I", make_header(8, 8192)))
        invalid_words[0] = (1 << 31) | 42
        invalid = current.parse_vdif_header(struct.pack("<8I", *invalid_words))
        self.assertTrue(invalid.invalid)
        self.assertFalse(invalid.legacy)

        legacy_words = invalid_words.copy()
        legacy_words[0] = (1 << 30) | 42
        legacy = current.parse_vdif_header(struct.pack("<8I", *legacy_words))
        self.assertFalse(legacy.invalid)
        self.assertTrue(legacy.legacy)
        for reader in (current, display, dump):
            padded = reader.parse_vdif_header(struct.pack("<8I", *legacy_words), legacy_7mm=True)
            self.assertTrue(padded.invalid)
            self.assertFalse(padded.legacy)

    def test_spectrum_finds_complex_tone(self):
        sample_rate = 256e6
        nfft = 4096
        tone_bin = 321
        index = np.arange(nfft)
        samples = 80.0 * np.exp(2j * np.pi * tone_bin * index / nfft)
        i_values = np.rint(samples.real).clip(-128, 127).astype(np.int8)
        q_values = np.rint(samples.imag).clip(-128, 127).astype(np.int8)
        payload = (np.column_stack((i_values, q_values)).view(np.uint8) ^ 0x80).tobytes()

        with tempfile.TemporaryDirectory() as directory:
            path = pathlib.Path(directory) / "tone.vdif"
            plot_path = pathlib.Path(directory) / "tone.png"
            interactive_path = pathlib.Path(directory) / "tone.html"
            with path.open("wb") as stream:
                stream.write(make_header(8, len(payload)))
                stream.write(payload)
            result = current.calculate_spectrum(
                [path], sample_rate_hz=sample_rate, nfft=nfft, max_frames=None
            )
            current.plot_spectrum(
                result, interactive_path, None, "upper", "Test spectrum"
            )
            interactive = interactive_path.read_text(encoding="utf-8")
            self.assertIn("Mouse wheel: zoom frequency", interactive)
            self.assertIn('canvas.addEventListener("wheel"', interactive)
            self.assertIn('canvas.addEventListener("pointerdown"', interactive)
            self.assertIn("Frequency:", interactive)
            if importlib.util.find_spec("matplotlib") is not None:
                current.plot_spectrum(result, plot_path, None, "upper", None)
                self.assertGreater(plot_path.stat().st_size, 1000)

        peak_hz = result.frequency_hz[np.argmax(result.psd_dbfs_hz)]
        expected_hz = tone_bin * sample_rate / nfft
        self.assertAlmostEqual(peak_hz, expected_hz)
        self.assertEqual(result.averages, 1)
        self.assertEqual(result.stats.frames_used, 1)

    def test_offset_binary_qi_order(self):
        samples = historical.decode_old_qi_payload(
            bytes((128, 128, 127, 129, 255, 0))
        )
        np.testing.assert_array_equal(samples, [0 + 0j, 1 - 1j, -128 + 127j])

    def test_twos_complement_qi_order(self):
        samples = historical.decode_old_qi_payload(
            bytes((0xFF, 0x02, 0x03, 0xFC)), "twos-complement"
        )
        np.testing.assert_array_equal(samples, [2 - 1j, -4 + 3j])

    def test_old_spectrum_finds_positive_complex_tone(self):
        sample_rate = 256e6
        nfft = 4096
        tone_bin = 211
        index = np.arange(nfft)
        values = 70.0 * np.exp(2j * np.pi * tone_bin * index / nfft)
        q = np.rint(values.imag).clip(-128, 127).astype(np.int16) + 128
        i = np.rint(values.real).clip(-128, 127).astype(np.int16) + 128
        payload = np.column_stack((q, i)).astype(np.uint8).tobytes()

        with tempfile.TemporaryDirectory() as directory:
            path = pathlib.Path(directory) / "old-tone.vdif"
            with path.open("wb") as stream:
                stream.write(make_header(8, len(payload), thread_id=9, payload_only=True))
                stream.write(payload)
            result = historical.calculate_old_spectrum(
                [path], sample_rate_hz=sample_rate, nfft=nfft, max_frames=None
            )

        peak_hz = result.frequency_hz[np.argmax(result.psd_dbfs_hz)]
        self.assertAlmostEqual(peak_hz, tone_bin * sample_rate / nfft)
        self.assertEqual(result.stats.frames_used, 1)
        self.assertEqual(result.bits_per_sample, 8)


if __name__ == "__main__":
    unittest.main()

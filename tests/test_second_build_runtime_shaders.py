import os
import tempfile
import types
import unittest
from pathlib import Path
from unittest import mock

from porter import phone_port, runtime_update


class SecondBuildRuntimeShadersTests(unittest.TestCase):
    def test_phone_port_collects_captured_shaders_from_installed_data_dir(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            data_dir = root / "game-data"
            src_cap = data_dir / "captured_shaders"
            src_cap.mkdir(parents=True)
            valid = src_cap / "0123456789abcdef.bin"
            valid.write_bytes(b"BTCDBTCDshaderdata")
            ignored = src_cap / "not_a_shader.txt"
            ignored.write_text("ignore", encoding="utf-8")

            stub = types.SimpleNamespace(
                o=types.SimpleNamespace(app=True),
                package="com.nx.test",
                data_dir=lambda: data_dir,
            )
            dst_cap = root / "work" / "android" / "captured_shaders"
            with mock.patch("porter.datapack.files_folder", return_value=root / "missing"):
                copied = phone_port.PhonePort.collect_captured_shaders(stub, dst_cap)

            self.assertEqual(copied, 1)
            self.assertTrue((dst_cap / "0123456789abcdef.bin").is_file())
            self.assertFalse((dst_cap / "not_a_shader.txt").exists())

    def test_runtime_update_syncs_captured_shaders_into_workspace(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            tid = "0100123456789000"
            pack = root / "pack"
            src_cap = pack / "captured_shaders"
            src_cap.mkdir(parents=True)
            (src_cap / "fedcba9876543210.bin").write_bytes(b"BTCDBTCDpayload")

            with mock.patch.dict(os.environ, {"NX2A_WORK": str(root / "work")}):
                copied = runtime_update.sync_captured_shaders(pack, tid, {"title_id": tid})

            self.assertEqual(copied, 1)
            synced = root / "work" / f"{tid}_build" / "android" / "captured_shaders" / "fedcba9876543210.bin"
            self.assertTrue(synced.is_file())


if __name__ == "__main__":
    unittest.main()

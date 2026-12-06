"""Update 1.11 discovery in launcher/tlou_launcher.pyw and tools/probe_tlou.py: the launcher's own
param.sfo reader (the release package does not ship tools/install_update.py) and update folders
extracted with a uroot folder inside."""
from paths import ROOT
import importlib.machinery
import importlib.util
import os
import shutil
import struct
import tempfile
import unittest
from pathlib import Path
from unittest import mock

REPO = ROOT.parent


def _load_module(name, path):
    loader = importlib.machinery.SourceFileLoader(name, str(path))
    spec = importlib.util.spec_from_loader(name, loader)
    module = importlib.util.module_from_spec(spec)
    loader.exec_module(module)
    return module


def _build_sfo(entries):
    """A minimal PS4 param.sfo from {key: str | int}."""
    key_blob, val_blob, index = bytearray(), bytearray(), bytearray()
    keys_offset = 20 + len(entries) * 16
    for key, value in sorted(entries.items()):
        key_at = len(key_blob)
        key_blob.extend(key.encode("ascii") + b"\x00")
        val_at = len(val_blob)
        if isinstance(value, int):
            kind, raw = 0x0404, struct.pack("<I", value)
            length = max_len = 4
        else:
            kind, raw = 0x0204, value.encode("utf-8") + b"\x00"
            length = len(raw)
            max_len = (length + 3) & ~3
            raw = raw.ljust(max_len, b"\x00")
        val_blob.extend(raw)
        index.extend(struct.pack("<HHIII", key_at, kind, length, max_len, val_at))
    while len(key_blob) % 4:
        key_blob.append(0)
    values_offset = keys_offset + len(key_blob)
    header = struct.pack("<IIIII", 0x46535000, 0x00000101, keys_offset, values_offset, len(entries))
    return bytes(header + index + key_blob + val_blob)


def _write_dump(folder, sfo_entries, eboot_bytes=b"ELF-1.11"):
    (folder / "sce_sys").mkdir(parents=True, exist_ok=True)
    (folder / "eboot.bin").write_bytes(eboot_bytes)
    (folder / "sce_sys/param.sfo").write_bytes(_build_sfo(sfo_entries))


UPDATE_SFO = {"CATEGORY": "gp", "TITLE_ID": "CUSA00552", "APP_VER": "01.11"}


class LauncherUpdateTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.launcher = _load_module("tlou_launcher_update_test", REPO / "launcher/tlou_launcher.pyw")
        cls.probe = _load_module("probe_tlou_update_test", REPO / "tools/probe_tlou.py")

    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="tlou-update-test-"))
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.game = self.tmp / "CUSA00552"
        # 1.00's executable: it imports sceRemoteplayGetConnectionStatus (NID g3PNjYKWqnQ).
        _write_dump(self.game, {"CATEGORY": "gd", "TITLE_ID": "CUSA00552", "APP_VER": "01.00", "ATTRIBUTE": 0},
                    eboot_bytes=b"\x00" * 32 + b"g3PNjYKWqnQ" + b"\x00" * 32)
        environment = mock.patch.dict(os.environ)
        environment.start()
        self.addCleanup(environment.stop)
        os.environ.pop("TLOU_UPDATE", None)

    def test_sfo_reader_parses_strings_and_integers(self):
        parsed = self.launcher.sfo_values(self.game / "sce_sys/param.sfo")
        self.assertEqual((parsed["CATEGORY"], parsed["TITLE_ID"], parsed["APP_VER"], parsed["ATTRIBUTE"]),
                         ("gd", "CUSA00552", "01.00", 0))

    def test_update_found_without_install_update(self):
        patch = self.tmp / "CUSA00552-patch"
        _write_dump(patch, UPDATE_SFO)
        with mock.patch.object(self.launcher, "tool", side_effect=ModuleNotFoundError("install_update")):
            self.assertEqual(self.launcher.check_update_folder(patch, self.game), (patch, None))
            self.assertTrue(self.launcher.game_has_update({"game": str(self.game)}))

    def test_uroot_found_by_launcher_and_probe(self):
        patch = self.tmp / "CUSA00552-patch"
        _write_dump(patch / "uroot", UPDATE_SFO)
        self.assertEqual(self.launcher.found_update(self.game), patch / "uroot")
        self.assertEqual(self.launcher.check_update_folder(patch, self.game), (patch / "uroot", None))
        self.assertTrue(self.launcher.game_has_update({"game": str(self.game)}))
        self.assertEqual(self.probe.find_update(self.game), (patch / "uroot").resolve())

    def test_corrupt_sfo_is_not_an_update(self):
        patch = self.tmp / "CUSA00552-patch"
        _write_dump(patch, UPDATE_SFO)
        (patch / "sce_sys/param.sfo").write_bytes(b"CORRUPT_DATA_1234567890")
        root, problem = self.launcher.check_update_folder(patch, self.game)
        self.assertIsNone(root)
        self.assertIsNotNone(problem)
        self.assertFalse(self.launcher.game_has_update({"game": str(self.game)}))


if __name__ == "__main__":
    unittest.main()

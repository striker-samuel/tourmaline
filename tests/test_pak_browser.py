#!/usr/bin/env python3
"""Focused browser/manifest regression checks (no Qt or engine build)."""
import importlib.util
import struct
import tempfile
import unittest
import zlib
import zipfile
from pathlib import Path

SPEC = importlib.util.spec_from_file_location(
    "pak_browser", Path(__file__).resolve().parents[1] / "tools" / "pak_browser.py"
)
browser = importlib.util.module_from_spec(SPEC)
import sys
sys.modules[SPEC.name] = browser
SPEC.loader.exec_module(browser)


def pak_bytes(entries):
    payload = bytearray(32)
    toc = bytearray()
    for slot, (kind, path, data) in enumerate(entries):
        offset = len(payload)
        payload += data
        encoded = path.encode("utf-8")
        toc += struct.pack(
            "<QIIQQIII", browser.fnv1a64(path), kind, 0,
            offset, len(data), slot, zlib.crc32(data), len(encoded)
        ) + encoded
    toc_offset = len(payload)
    struct.pack_into("<IIIQQI", payload, 0, browser.KPAK_MAGIC,
                     0, 0, toc_offset, len(entries), 0)
    return bytes(payload + toc +
                 struct.pack("<QQII", toc_offset, len(entries),
                             zlib.crc32(toc), browser.KPAK_FOOTER_MAGIC))


def ids_blob(scene="main"):
    path = b"world.tour"
    name = scene.encode()
    # Scene kind in the current catalog ABI (0 is Nil).
    return (struct.pack("<IIIQBI", 0x52544449, 1, 1, 0x1001, browser.CATALOG_KIND_BY_NAME["scene"], len(path))
            + path + struct.pack("<I", len(name)) + name)


class BrowserTests(unittest.TestCase):
    def test_skybox_is_catalogued_and_readable(self):
        data = b'{"skyColor":[0,0,1]}'
        pak = browser.parse_pak("sky.pak", pak_bytes([(44, "content/blue.skybox", data)]))
        self.assertTrue(pak.valid, pak.error)
        entry, = pak.entries
        self.assertEqual(entry.kind_name, "Skybox")
        self.assertEqual(browser.CATALOG_KIND_BY_NAME["skybox"], 44)
        self.assertTrue(entry.vfs_visible)
        self.assertEqual(pak.stored_payload(entry), data)

    def test_particle_program_is_catalogued_and_readable(self):
        data = b"FXP2"
        pak = browser.parse_pak("fx.pak", pak_bytes([(123, "content/wall.tourfx", data)]))
        self.assertTrue(pak.valid, pak.error)
        entry, = pak.entries
        self.assertEqual(entry.kind_name, "ParticleEffect")
        self.assertEqual(browser.CATALOG_KIND_BY_NAME["particleeffect"], 123)
        self.assertTrue(entry.vfs_visible)
        self.assertEqual(pak.stored_payload(entry), data)

    def test_settings_metadata(self):
        ini = b"[gi.Static]\nsource=pages\n"
        pak = browser.parse_pak("defaults.pak", pak_bytes([(144, "settings.ini", ini)]))
        self.assertTrue(pak.valid, pak.error)
        entry, = pak.entries
        self.assertEqual(entry.kind_name, "Settings")
        self.assertFalse(entry.vfs_visible)
        self.assertEqual(pak.stored_payload(entry), ini)

    def test_pack_content(self):
        spec = importlib.util.spec_from_file_location(
            "pack_content", Path(browser.__file__).with_name("pack_content.py"))
        packer = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(packer)
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            store = root / "shared assets"
            paks = store / "paks"
            paks.mkdir(parents=True)
            app = root / "App.exe"
            app.write_bytes(b"app")
            (root / "tourmaline-content-dir.txt").write_text(str(store))
            (root / "unrelated.dll").touch()
            (store / "raw.gltf").touch()
            (paks / "engine-shaders.pak").write_bytes(b"stale")
            data = pak_bytes([(browser.KIND_BY_NAME["Scene"], "world", b"scene")])
            (root / "engine-shaders.pak").write_bytes(data)
            with self.assertRaisesRegex(ValueError, "No cooked"):
                packer.pack(app, store)
            (paks / "world.pak").write_bytes(data)
            (paks / "game.tapp").write_text("appmanifest 2\nentry world.pak main\n[paks]\nworld.pak\n")
            archive = packer.pack(app, store)
            with zipfile.ZipFile(archive) as z:
                self.assertEqual(z.read("content/paks/world.pak"), data)
                self.assertEqual(z.read("engine-shaders.pak"), data)
                self.assertIn("content/paks/game.tapp", z.namelist())
                self.assertNotIn("tourmaline-content-dir.txt", z.namelist())
                self.assertNotIn("content/paks/engine-shaders.pak", z.namelist())
                self.assertNotIn("unrelated.dll", z.namelist())
                self.assertNotIn("raw.gltf", z.namelist())
            original = archive.read_bytes()
            (paks / "world.pak").write_bytes(data[:32] + b"!" + data[33:])
            with self.assertRaisesRegex(ValueError, "CRC mismatch"):
                packer.pack(app, store)
            self.assertEqual(archive.read_bytes(), original)
            (paks / "world.pak").rename(paks / "other.pak")
            with self.assertRaisesRegex(ValueError, "missing packaged member"):
                packer.pack(app, store)

    def test_smpa_and_lazy_crc(self):
        data = pak_bytes([(browser.KIND_BY_NAME["Sound"], "audio/example.wav", b"RIFFtest"),
                          (browser.KIND_BY_NAME["Identity"], "#ids", ids_blob())])
        pak = browser.parse_pak("demo.pak", data)
        self.assertTrue(pak.valid, pak.error)
        self.assertTrue(pak.crc_ok)
        self.assertEqual([e.slot for e in pak.entries], [0, 1])
        self.assertTrue(pak.entries[0].vfs_visible)
        self.assertIsNone(pak.entries[0].page_crc_ok)
        self.assertEqual(pak.payload(pak.entries[0])[0], b"RIFFtest")
        self.assertEqual(pak.entries[0].page_crc_ok, True)
        self.assertEqual(browser.package_id_info(pak)["rows"][0]["scene"], "main")

    def test_bad_page_and_toc_are_independent(self):
        original = pak_bytes([(browser.KIND_BY_NAME["Sound"], "audio/example.wav", b"RIFFtest")])
        corrupt = bytearray(original)
        corrupt[32] ^= 0x01
        pak = browser.parse_pak("bad.pak", bytes(corrupt))
        self.assertTrue(pak.valid, pak.error)
        self.assertFalse(pak.verify_page(pak.entries[0]))
        self.assertTrue(pak.verify_all())
        corrupt[-6] ^= 1
        self.assertFalse(browser.parse_pak("bad.pak", bytes(corrupt)).valid)

    def test_tapp_release_pointer(self):
        with tempfile.TemporaryDirectory() as root:
            root = Path(root)
            (root / "world.pak").write_bytes(
                pak_bytes([(browser.KIND_BY_NAME["Identity"], "#ids", ids_blob())]))
            tapp = root / "release.tapp"
            tapp.write_text('appmanifest 2\nentry world.pak main\n'
                            '[paks]\nworld.pak\n')
            self.assertEqual(browser.cli_dump(str(tapp), validate=True), 0)
            m = browser.load_tapp(str(tapp))
            self.assertEqual(m.entry_scene, "main")
            self.assertEqual(m.paks, ["world.pak"])
            tapp.write_text('appmanifest 2\nentry world.pak main\n'
                            '[paks]\n../escape.pak\n')
            self.assertFalse(browser.load_tapp(str(tapp)).valid)

    def test_old_epoch_rejected(self):
        raw = bytearray(pak_bytes([]))
        for magic in (b"SMP4", b"SMP8", b"SMP9"):
            raw[:4] = magic
            self.assertFalse(browser.parse_pak("old.pak", bytes(raw)).valid)

    def test_reserved_kind_values_rejected(self):
        for kind in (0, 13, 255):
            self.assertFalse(browser.parse_pak("bad.pak", pak_bytes([(kind, "bad", b"x")])).valid)
        self.assertEqual(browser.KINDS[0], "Nil")


if __name__ == "__main__":
    unittest.main()

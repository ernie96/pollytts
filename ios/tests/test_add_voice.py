"""Tests for ios/add_voice.py with a dummy .ipa and small fake bundles (no real engine or voice data).

  python -I -m unittest discover -s ios/tests -v
"""
from __future__ import annotations

import hashlib
import json
import os
import stat
import subprocess
import sys
import tempfile
import unittest
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "ios"))
import add_voice  # noqa: E402

APPEX = "Payload/PollyTTS.app/PlugIns/PollyVoice.appex/"
ELF = b"\x7fELF" + b"\x01\x01\x01" + bytes(57)
IVONA_DIR = "kindle_ivona_android/voices/tts/ivona"


def write(path: Path, data: bytes | str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(data.encode() if isinstance(data, str) else data)


def make_bundle(root: Path) -> Path:
    b = root / "bundle"
    m = b / "madeleine_ntts"
    write(m / "engine" / "sysroot_lib" / "libc.so.6", ELF + b"libc")
    write(m / "engine" / "notes.h", "skipped")
    write(m / "tools" / "tts_synth", ELF + b"synth")
    write(m / "assets" / "model.bin", b"x" * 100)
    it = m / "ivonatts"
    for vid, name, lang, lib in (("en_us_salli24_a11y", "Salli", "en-US", "liblanguage_english.so"),
                                 ("fr_fr_lea24_a11y", "Léa", "fr-FR", "liblanguage_french.so")):
        write(it / f"{vid}.json", json.dumps({"visible_name": name, "gender": "Female", "sample_rate": 24000,
                                              "language_codes": [lang]}))
        write(it / "addons" / f"{vid}.mpa", b"addon")
        write(it / lib, ELF + lib.encode())
        write(it / f"lang_{vid}.dat", b"d" * 10)
    write(it / "libtts_engine.so", ELF + b"engine")
    write(it / "dependencies.json", json.dumps({
        "en_us_salli24_a11y": [{"language_data": ["lang_en_us_salli24_a11y.dat"],
                                "language_library": "liblanguage_english.so"}],
        "fr_fr_lea24_a11y": [{"language_data": ["lang_fr_fr_lea24_a11y.dat"],
                              "language_library": "liblanguage_french.so"}],
    }))
    write(b / "common" / "tflite_stub" / "libtensorflowlite_c.so", ELF + b"stub")
    write(b / "common" / "tflite_stub" / "tflite_calls.h", "/* calls */")
    k = b / "kindle_ivona_android"
    write(k / "sysroot" / "system" / "lib" / "libc.so", ELF + b"bionic")
    write(k / "tools" / "ivona_android_synth", ELF + b"isynth")
    write(k / "contentsupport.json", json.dumps({"supportPacks": [
        {"install_location": f"/x/{v}/", "display_name": n, "language": "en_US"}
        for v, n in (("eng.usa.nina", "Nina"), ("eng.gbr.abbey", "Abbey"))]}))
    for v in ("eng.usa.nina", "eng.gbr.abbey"):
        d = b / IVONA_DIR / v
        write(d / "libttsivonavoice.so", ELF + v.encode())
        write(d / "vox_data", b"v" * (add_voice.STORE_ABOVE_BYTES + 10))
        write(d / "meta.json", json.dumps({"gender": "Female"}))
    return b


def sha(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def make_ipa(path: Path, build: dict | None, extra: dict[str, bytes] | None = None) -> Path:
    with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED) as z:
        exe = zipfile.ZipInfo("Payload/PollyTTS.app/PollyTTS")
        exe.external_attr = (stat.S_IFREG | 0o755) << 16
        z.writestr(exe, b"app binary")
        z.writestr("Payload/PollyTTS.app/Info.plist", b"<plist/>")
        appex_exe = zipfile.ZipInfo(APPEX + "PollyVoice")
        appex_exe.external_attr = (stat.S_IFREG | 0o755) << 16
        z.writestr(appex_exe, b"extension binary")
        if build is not None:
            z.writestr(APPEX + "aot_build.json", json.dumps(build))
        for name, data in (extra or {}).items():
            z.writestr(name, data)
    return path


def build_info(bundle: Path, engine: str, voice: str, rels: list[str]) -> dict:
    return {"format": 1, "engine": engine, "voice": voice, "voice_name": voice,
            "libraries": {r: sha(bundle / r) for r in rels}}


NEURAL_LIBS = [
    "madeleine_ntts/engine/sysroot_lib/libc.so.6",
    "madeleine_ntts/tools/tts_synth",
    "madeleine_ntts/ivonatts/libtts_engine.so",
    "madeleine_ntts/ivonatts/liblanguage_english.so",
    "common/tflite_stub/libtensorflowlite_c.so",
]
NINA_LIBS = [
    "kindle_ivona_android/sysroot/system/lib/libc.so",
    "kindle_ivona_android/tools/ivona_android_synth",
    f"{IVONA_DIR}/eng.usa.nina/libttsivonavoice.so",
]


class AddVoiceTest(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        self.bundle = make_bundle(self.root)

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def test_adds_neural_voice_and_manifest(self) -> None:
        ipa = make_ipa(self.root / "ci.ipa", build_info(self.bundle, "neural", "en_us_salli24_a11y", NEURAL_LIBS))
        out = add_voice.add_voice(ipa, self.bundle, "en_us_salli24_a11y", self.root / "out.ipa")
        with zipfile.ZipFile(out) as z:
            names = set(z.namelist())
            data = APPEX + "VoiceData/"
            self.assertIn(data + "madeleine_ntts/ivonatts/liblanguage_english.so", names)
            self.assertIn(data + "madeleine_ntts/ivonatts/lang_en_us_salli24_a11y.dat", names)
            self.assertIn(data + "common/tflite_stub/libtensorflowlite_c.so", names)
            self.assertNotIn(data + "madeleine_ntts/ivonatts/liblanguage_french.so", names)
            self.assertNotIn(data + "madeleine_ntts/engine/notes.h", names)
            manifest = json.loads(z.read(data + "voices.json"))
            self.assertEqual(manifest["voices"], [{
                "id": "en_us_salli24_a11y", "name": "Salli", "language": "en-US", "engine": "neural",
                "gender": "Female", "sample_rate": 24000}])
            # Original entries are kept with their permissions.
            exe = z.getinfo("Payload/PollyTTS.app/PollyTTS")
            self.assertEqual((exe.external_attr >> 16) & 0o777, 0o755)
            self.assertEqual(z.read(APPEX + "PollyVoice"), b"extension binary")
            self.assertIsNone(z.testzip())

    def test_adds_ivona_voice_and_stores_large_files(self) -> None:
        ipa = make_ipa(self.root / "ci.ipa", build_info(self.bundle, "ivona", "eng.usa.nina", NINA_LIBS))
        out = add_voice.add_voice(ipa, self.bundle, "eng.usa.nina", self.root / "nina.ipa")
        with zipfile.ZipFile(out) as z:
            info = z.getinfo(APPEX + f"VoiceData/{IVONA_DIR}/eng.usa.nina/vox_data")
            self.assertEqual(info.compress_type, zipfile.ZIP_STORED)
            manifest = json.loads(z.read(APPEX + "VoiceData/voices.json"))
            self.assertEqual(manifest["voices"][0]["sample_rate"], 22050)
            self.assertEqual(manifest["voices"][0]["engine"], "ivona")
            self.assertFalse(any("eng.gbr.abbey" in n for n in z.namelist()))

    def test_replaces_voice_already_in_ipa(self) -> None:
        old = APPEX + "VoiceData/old_voice_file"
        ipa = make_ipa(self.root / "ci.ipa", build_info(self.bundle, "neural", "en_us_salli24_a11y", NEURAL_LIBS),
                       {old: b"old"})
        out = add_voice.add_voice(ipa, self.bundle, "en_us_salli24_a11y", self.root / "out.ipa")
        with zipfile.ZipFile(out) as z:
            self.assertNotIn(old, z.namelist())

    def test_refuses_voice_of_other_engine(self) -> None:
        ipa = make_ipa(self.root / "ci.ipa", build_info(self.bundle, "neural", "en_us_salli24_a11y", NEURAL_LIBS))
        with self.assertRaisesRegex(add_voice.AddVoiceError, "ivona voice"):
            add_voice.add_voice(ipa, self.bundle, "eng.usa.nina", self.root / "out.ipa")
        self.assertFalse((self.root / "out.ipa").exists())

    def test_refuses_voice_whose_libraries_were_not_translated(self) -> None:
        ipa = make_ipa(self.root / "ci.ipa", build_info(self.bundle, "neural", "en_us_salli24_a11y", NEURAL_LIBS))
        with self.assertRaisesRegex(add_voice.AddVoiceError, "liblanguage_french.so was not part"):
            add_voice.add_voice(ipa, self.bundle, "fr_fr_lea24_a11y", self.root / "out.ipa")
        ipa2 = make_ipa(self.root / "ci2.ipa", build_info(self.bundle, "ivona", "eng.usa.nina", NINA_LIBS))
        with self.assertRaisesRegex(add_voice.AddVoiceError, "eng.gbr.abbey/libttsivonavoice.so was not part"):
            add_voice.add_voice(ipa2, self.bundle, "eng.gbr.abbey", self.root / "out.ipa")

    def test_refuses_changed_library(self) -> None:
        build = build_info(self.bundle, "neural", "en_us_salli24_a11y", NEURAL_LIBS)
        build["libraries"]["madeleine_ntts/tools/tts_synth"] = "0" * 64
        ipa = make_ipa(self.root / "ci.ipa", build)
        with self.assertRaisesRegex(add_voice.AddVoiceError, "differs"):
            add_voice.add_voice(ipa, self.bundle, "en_us_salli24_a11y", self.root / "out.ipa")

    def test_same_language_voice_can_share_a_build(self) -> None:
        # A second English neural voice uses the same libraries, so a Salli build works for it.
        it = self.bundle / "madeleine_ntts" / "ivonatts"
        write(it / "en_gb_amy24_a11y.json", json.dumps({"visible_name": "Amy", "language_codes": ["en-GB"]}))
        write(it / "addons" / "en_gb_amy24_a11y.mpa", b"addon")
        deps = json.loads((it / "dependencies.json").read_text())
        deps["en_gb_amy24_a11y"] = deps["en_us_salli24_a11y"]
        write(it / "dependencies.json", json.dumps(deps))
        ipa = make_ipa(self.root / "ci.ipa", build_info(self.bundle, "neural", "en_us_salli24_a11y", NEURAL_LIBS))
        out = add_voice.add_voice(ipa, self.bundle, "en_gb_amy24_a11y", self.root / "amy.ipa")
        with zipfile.ZipFile(out) as z:
            manifest = json.loads(z.read(APPEX + "VoiceData/voices.json"))
        self.assertEqual(manifest["voices"][0]["name"], "Amy")
        self.assertEqual(manifest["voices"][0]["gender"], "Female")

    def _both_neural_build(self) -> dict:
        return build_info(self.bundle, "neural", "neural-all",
                          NEURAL_LIBS + ["madeleine_ntts/ivonatts/liblanguage_french.so"])

    def test_adds_several_voices_sharing_files_once(self) -> None:
        ipa = make_ipa(self.root / "ci.ipa", self._both_neural_build())
        out = add_voice.add_voice(ipa, self.bundle, ["en_us_salli24_a11y", "fr_fr_lea24_a11y"], self.root / "out.ipa")
        with zipfile.ZipFile(out) as z:
            names = z.namelist()
            manifest = json.loads(z.read(APPEX + "VoiceData/voices.json"))
        self.assertEqual([v["id"] for v in manifest["voices"]], ["en_us_salli24_a11y", "fr_fr_lea24_a11y"])
        data = APPEX + "VoiceData/"
        self.assertIn(data + "madeleine_ntts/ivonatts/liblanguage_french.so", names)
        self.assertIn(data + "madeleine_ntts/ivonatts/liblanguage_english.so", names)
        # Files both voices use are stored once (a duplicate zip entry would break the .ipa).
        self.assertEqual(len(names), len(set(names)))

    def test_all_adds_every_voice_the_build_covers(self) -> None:
        ipa = make_ipa(self.root / "ci.ipa", self._both_neural_build())
        out = add_voice.add_voice(ipa, self.bundle, ["all"], self.root / "out.ipa")
        with zipfile.ZipFile(out) as z:
            manifest = json.loads(z.read(APPEX + "VoiceData/voices.json"))
        self.assertEqual(sorted(v["id"] for v in manifest["voices"]), ["en_us_salli24_a11y", "fr_fr_lea24_a11y"])
        # A build without French code: "all" leaves Léa out instead of failing.
        ipa2 = make_ipa(self.root / "ci2.ipa", build_info(self.bundle, "neural", "en_us_salli24_a11y", NEURAL_LIBS))
        out2 = add_voice.add_voice(ipa2, self.bundle, ["all"], self.root / "out2.ipa")
        with zipfile.ZipFile(out2) as z:
            manifest = json.loads(z.read(APPEX + "VoiceData/voices.json"))
        self.assertEqual([v["id"] for v in manifest["voices"]], ["en_us_salli24_a11y"])

    def test_arabic_language_code_is_the_one_ios_uses(self) -> None:
        self.assertEqual(add_voice.ios_language("arb"), "ar-001")
        self.assertEqual(add_voice.ios_language("en-US"), "en-US")

    def test_refuses_duplicate_voice(self) -> None:
        ipa = make_ipa(self.root / "ci.ipa", self._both_neural_build())
        with self.assertRaisesRegex(add_voice.AddVoiceError, "more than once"):
            add_voice.add_voice(ipa, self.bundle, ["en_us_salli24_a11y", "en_us_salli24_a11y"], self.root / "o.ipa")

    def test_command_line_several_voices(self) -> None:
        ipa = make_ipa(self.root / "ci.ipa", self._both_neural_build())
        rc = add_voice.main([str(ipa), "en_us_salli24_a11y", "fr_fr_lea24_a11y", "--bundle", str(self.bundle)])
        self.assertEqual(rc, 0)
        self.assertTrue((self.root / "PollyTTS-neural-all.ipa").is_file())

    def test_rejects_ipa_without_build_info_or_extension(self) -> None:
        ipa = make_ipa(self.root / "ci.ipa", None)
        with self.assertRaisesRegex(add_voice.AddVoiceError, "aot_build.json is missing"):
            add_voice.add_voice(ipa, self.bundle, "en_us_salli24_a11y", self.root / "out.ipa")
        bare = self.root / "bare.ipa"
        with zipfile.ZipFile(bare, "w") as z:
            z.writestr("Payload/Other.app/Info.plist", b"")
        with self.assertRaisesRegex(add_voice.AddVoiceError, "not a Polly TTS"):
            add_voice.add_voice(bare, self.bundle, "en_us_salli24_a11y", self.root / "out.ipa")

    def test_command_line_default_output_name(self) -> None:
        ipa = make_ipa(self.root / "ci.ipa", build_info(self.bundle, "neural", "en_us_salli24_a11y", NEURAL_LIBS))
        rc = add_voice.main([str(ipa), "en_us_salli24_a11y", "--bundle", str(self.bundle)])
        self.assertEqual(rc, 0)
        self.assertTrue((self.root / "PollyTTS-en_us_salli24_a11y.ipa").is_file())
        self.assertEqual(add_voice.main([str(ipa), "fr_fr_lea24_a11y", "--bundle", str(self.bundle)]), 1)

    def _encrypted(self, password: str) -> Path:
        """The .ipa packed as the workflow does it: 7-Zip, AES, encrypted file names."""
        ipa = make_ipa(self.root / "PollyTTS-neural-x-unsigned.ipa",
                       build_info(self.bundle, "neural", "en_us_salli24_a11y", NEURAL_LIBS))
        archive = self.root / "ci" / (ipa.name + ".7z")
        archive.parent.mkdir()
        subprocess.run([add_voice.find_seven_zip(), "a", "-t7z", "-mhe=on", f"-p{password}", str(archive), str(ipa)],
                       check=True, capture_output=True)
        ipa.unlink()
        return archive

    def test_opens_encrypted_ipa_from_workflow(self) -> None:
        try:
            add_voice.find_seven_zip()
        except add_voice.AddVoiceError:
            self.skipTest("7-Zip not installed")
        archive = self._encrypted("correct horse battery")
        os.environ["POLLYTTS_IPA_PASSWORD"] = "correct horse battery"
        try:
            rc = add_voice.main([str(archive), "en_us_salli24_a11y", "--bundle", str(self.bundle)])
            self.assertEqual(rc, 0)
            out = archive.parent / "PollyTTS-en_us_salli24_a11y.ipa"
            with zipfile.ZipFile(out) as z:
                self.assertIn(APPEX + "VoiceData/voices.json", z.namelist())
            # Only the result is left next to the archive; the decrypted .ipa was temporary.
            self.assertEqual(sorted(p.name for p in archive.parent.iterdir()), sorted([archive.name, out.name]))
            os.environ["POLLYTTS_IPA_PASSWORD"] = "wrong password"
            out.unlink()
            self.assertEqual(add_voice.main([str(archive), "en_us_salli24_a11y", "--bundle", str(self.bundle)]), 1)
            self.assertFalse(out.exists())
        finally:
            del os.environ["POLLYTTS_IPA_PASSWORD"]


if __name__ == "__main__":
    unittest.main()

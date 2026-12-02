"""Adds one voice from the local bundle to the .ipa built by CI, ready for a sideloading tool.

  python -I ios/add_voice.py IPA_OR_IPA_7Z VOICE_ID [--bundle DIR] [--out FILE]

The workflow uploads the .ipa inside an encrypted .ipa.7z; give that file directly. The script
opens it with 7-Zip, using POLLYTTS_IPA_PASSWORD or asking for the password.

The .ipa from CI holds the app, the speech extension and the engine's code translated for one
voice, but no voice data. This copies the voice's files (packaging/voice_files.py decides which)
into PollyVoice.appex/VoiceData/, writes VoiceData/voices.json, and saves a new .ipa (default:
PollyTTS-VOICE_ID.ipa next to IPA). Any voice already in the .ipa is replaced.

The voice must use exactly the engine files the .ipa was built from (checked with
PollyVoice.appex/aot_build.json); otherwise its code was not translated and it could not speak.
"""
from __future__ import annotations

import argparse
import getpass
import hashlib
import json
import os
import shutil
import subprocess
import sys
import tempfile
import zipfile
from dataclasses import dataclass
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "packaging"))
import voice_files  # noqa: E402

APPEX_SUFFIX = ".app/PlugIns/PollyVoice.appex/"
DATA_DIR = "VoiceData"
BUILD_INFO = "aot_build.json"
# Voice data hardly compresses; storing large files keeps packaging fast.
STORE_ABOVE_BYTES = 8 << 20


class AddVoiceError(Exception):
    pass


@dataclass(frozen=True)
class VoiceEntry:
    id: str
    name: str
    language: str
    engine: str
    gender: str
    sample_rate: int

    def as_json(self) -> dict:
        return {
            "id": self.id,
            "name": self.name,
            "language": self.language,
            "engine": self.engine,
            "gender": self.gender,
            "sample_rate": self.sample_rate,
        }


# Language codes in the bundle that iOS does not file under the right language. Polly uses "arb"
# (Modern Standard Arabic); Apple's own Arabic voices use "ar-001".
IOS_LANGUAGE = {"arb": "ar-001"}


def ios_language(code: str) -> str:
    return IOS_LANGUAGE.get(code, code)


def voice_entry(bundle: Path, voice_id: str) -> VoiceEntry:
    """Same fields and defaults as host/src/server/catalog.cpp, with the language as iOS expects it."""
    v = voice_files.find_voice(bundle, voice_id)
    if v.engine == "neural":
        meta = json.loads((bundle / voice_files.NEURAL / "ivonatts" / f"{voice_id}.json").read_text(encoding="utf-8"))
        return VoiceEntry(v.id, v.name, ios_language(v.language), "neural", meta.get("gender", "Female"),
                          int(meta.get("sample_rate", 24000)))
    gender = "Female"
    for f in sorted((bundle / voice_files.IVONA_VOICES / voice_id).glob("*.json")):
        g = json.loads(f.read_text(encoding="utf-8")).get("gender", "")
        if g:
            gender = g
            break
    return VoiceEntry(v.id, v.name, ios_language(v.language), "ivona", gender, 22050)


def sha256(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def is_elf(path: Path) -> bool:
    with path.open("rb") as f:
        return f.read(4) == b"\x7fELF"


def find_appex(names: list[str]) -> str:
    """Path of PollyVoice.appex/ inside the .ipa, e.g. Payload/PollyTTS.app/PlugIns/PollyVoice.appex/."""
    for n in names:
        if n.startswith("Payload/") and APPEX_SUFFIX in n:
            return n[: n.index(APPEX_SUFFIX) + len(APPEX_SUFFIX)]
    raise AddVoiceError("this is not a Polly TTS .ipa (no PollyVoice.appex inside)")


def check_build(build: dict, bundle: Path, voice: VoiceEntry, files: list[Path]) -> None:
    if build.get("engine") != voice.engine:
        raise AddVoiceError(
            f"{voice.id} is an {voice.engine} voice, but this .ipa was built for the {build.get('engine')} engine "
            f"({build.get('voice_name', build.get('voice'))}). Build an .ipa for {voice.id}."
        )
    libraries = build.get("libraries", {})
    for rel in files:
        path = bundle / rel
        if not is_elf(path):
            continue
        key = rel.as_posix()
        if key not in libraries:
            raise AddVoiceError(
                f"{key} was not part of this build (made for {build.get('voice')}). Build an .ipa for {voice.id}."
            )
        if libraries[key] != sha256(path):
            raise AddVoiceError(f"{key} differs from the file this .ipa was built from. Build an .ipa for {voice.id}.")


def covered_voices(build: dict, bundle: Path) -> list[str]:
    """Every voice in the bundle whose engine files this build has translated code for."""
    found = []
    for v in voice_files.list_voices(bundle):
        if v.engine != build.get("engine"):
            continue
        try:
            check_build(build, bundle, voice_entry(bundle, v.id), voice_files.voice_files(bundle, v.id))
        except AddVoiceError:
            continue
        found.append(v.id)
    if not found:
        raise AddVoiceError("no voice in the bundle matches the engine files this .ipa was built from")
    return found


def default_output(folder: Path, voice_ids: list[str], build_name: str) -> Path:
    """PollyTTS-VOICE.ipa for one voice; for several, named after the build (PollyTTS-neural-all.ipa)."""
    single = len(voice_ids) == 1 and voice_ids != ["all"]
    return folder / f"PollyTTS-{voice_ids[0] if single else build_name}.ipa"


def read_build(ipa: Path) -> dict:
    with zipfile.ZipFile(ipa) as z:
        appex = find_appex(z.namelist())
        try:
            return json.loads(z.read(appex + BUILD_INFO))
        except KeyError:
            raise AddVoiceError(f"{appex}{BUILD_INFO} is missing; use the .ipa from the iOS workflow") from None


def add_voice(ipa: Path, bundle: Path, voice_ids: str | list[str], out: Path) -> Path:
    """Adds the voices (or "all": every voice the build covers) to a copy of the .ipa."""
    if out.resolve() == ipa.resolve():
        raise AddVoiceError("the output file must differ from the input .ipa")
    ids = [voice_ids] if isinstance(voice_ids, str) else list(voice_ids)
    build = read_build(ipa)
    if ids == ["all"]:
        ids = covered_voices(build, bundle)
    if len(set(ids)) != len(ids):
        raise AddVoiceError("a voice is listed more than once")
    voices = []
    files: list[Path] = []
    for vid in ids:
        voice = voice_entry(bundle, vid)
        vfiles = voice_files.voice_files(bundle, vid)
        check_build(build, bundle, voice, vfiles)
        voices.append(voice)
        files += [f for f in vfiles if f not in files]
    # The extension runs one engine at one sample rate for all its voices.
    rates = {v.sample_rate for v in voices}
    if len(rates) > 1:
        raise AddVoiceError(f"these voices have different sample rates ({sorted(rates)}); use one .ipa per rate")
    with zipfile.ZipFile(ipa) as zin:
        appex = find_appex(zin.namelist())
        data_prefix = appex + DATA_DIR + "/"
        tmp = out.with_name(out.name + ".part")
        try:
            with zipfile.ZipFile(tmp, "w", zipfile.ZIP_DEFLATED) as zout:
                for info in zin.infolist():
                    if info.filename.startswith(data_prefix):
                        continue  # replaced below
                    with zin.open(info) as src, zout.open(info, "w") as dst:
                        shutil.copyfileobj(src, dst, 1 << 20)
                manifest = {"voices": [v.as_json() for v in voices]}
                zout.writestr(data_prefix + "voices.json", json.dumps(manifest, indent=2) + "\n")
                for rel in files:
                    path = bundle / rel
                    method = zipfile.ZIP_STORED if path.stat().st_size > STORE_ABOVE_BYTES else zipfile.ZIP_DEFLATED
                    zout.write(path, data_prefix + rel.as_posix(), compress_type=method)
            tmp.replace(out)
        finally:
            if tmp.exists():
                tmp.unlink()
    return out


SEVEN_ZIP_CANDIDATES = (r"C:\Program Files\7-Zip\7z.exe", r"C:\Program Files (x86)\7-Zip\7z.exe", "7z", "7zz")


def find_seven_zip() -> str:
    for c in SEVEN_ZIP_CANDIDATES:
        found = shutil.which(c) or (c if Path(c).is_file() else None)
        if found:
            return found
    raise AddVoiceError("7-Zip is needed to open the encrypted .ipa.7z from the workflow (install it from 7-zip.org)")


def decrypt_ipa(archive: Path, work: Path, password: str) -> Path:
    """Extracts the .ipa from the workflow's encrypted .ipa.7z into work/."""
    result = subprocess.run(
        [find_seven_zip(), "x", "-y", f"-p{password}", f"-o{work}", str(archive)],
        stdin=subprocess.DEVNULL, capture_output=True, text=True,
    )
    if result.returncode != 0:
        if "Wrong password" in result.stdout + result.stderr:
            raise AddVoiceError("wrong password for the .ipa.7z (it is the IPA_PASSWORD secret of the repository)")
        raise AddVoiceError(f"7-Zip could not extract {archive.name}: {result.stderr.strip() or result.stdout.strip()}")
    ipas = sorted(work.glob("*.ipa"))
    if len(ipas) != 1:
        raise AddVoiceError(f"{archive.name} should hold exactly one .ipa, found {len(ipas)}")
    return ipas[0]


def ipa_password() -> str:
    """POLLYTTS_IPA_PASSWORD if set, otherwise asked for in the console (not echoed)."""
    return os.environ.get("POLLYTTS_IPA_PASSWORD") or getpass.getpass("Password for the .ipa.7z: ")


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("ipa", type=Path, help="the .ipa.7z downloaded from the workflow, or an .ipa")
    ap.add_argument("voices", nargs="+", help="voice ids, or 'all' for every voice the build covers")
    ap.add_argument("--bundle", type=Path, default=ROOT / "bundle")
    ap.add_argument("--out", type=Path)
    a = ap.parse_args(argv)
    folder = (a.out.parent if a.out else a.ipa.parent).resolve()
    try:
        if a.ipa.name.lower().endswith(".7z"):
            with tempfile.TemporaryDirectory(dir=folder) as work:
                ipa = decrypt_ipa(a.ipa, Path(work), ipa_password())
                out = a.out or default_output(a.ipa.parent, a.voices, read_build(ipa)["voice"])
                result = add_voice(ipa, a.bundle, a.voices, out)
        else:
            out = a.out or default_output(a.ipa.parent, a.voices, read_build(a.ipa)["voice"])
            result = add_voice(a.ipa, a.bundle, a.voices, out)
    except (AddVoiceError, zipfile.BadZipFile, OSError) as e:
        print(f"add_voice: {e}", file=sys.stderr)
        return 1
    print(f"wrote {result} ({result.stat().st_size / 1e6:.1f} MB)")
    return 0


if __name__ == "__main__":
    sys.exit(main())

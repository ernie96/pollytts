"""Packs what the iOS build in CI needs from the engine for one voice into a zip file.

The iOS build translates the engines' ARM code to C ahead of time (aotgen), so CI needs the ARM
libraries and programs (ELF files) of that voice's engine, and coverage files that say which code
ran. It does not need voice data: the .ipa from CI gets the voice added afterwards with
add_voice.py. The zip contains Amazon's engine binaries, so it may only be uploaded to a private
repository (see ios/README.md).

  python -I ios/make_engine_inputs.py VOICE_ID [VOICE_ID ...] [--name NAME] --cov FILE [--cov FILE ...]
                                      [--record-coverage] [--bundle DIR] [--out DIR]

Several voices of one engine can go into one build (one .ipa with all of them); --name then names
the zip, pollytts-engine-NAME.zip, and NAME is what the workflow's voice field takes.

--cov adds an existing coverage file (PEMU_COVERAGE output, see tests/ios/coverage_run.py). Give the
engine's usual ones (Salli and Vicki for neural voices, Nina and Silke for Ivona voices).
--record-coverage also records coverage for VOICE_ID itself with corpus A, using
host/build/polly_run.exe (Unicorn backend; takes several minutes). It is needed when no coverage
file covers the voice's own libraries yet; the script stops with a message when that is the case.

Writes OUT/pollytts-engine-VOICE_ID.zip (default OUT: ios/engine_inputs).
"""
from __future__ import annotations

import argparse
import hashlib
import json
import subprocess
import sys
import zipfile
from pathlib import Path, PurePosixPath

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "packaging"))
import voice_files  # noqa: E402

IVONA_VOICE_DIR = "/data/securedStorageLocation/com.amazon.providers.contentsupport/tts/ivona"
FORMAT = 1

# Guest path -> folder in the bundle, as the engines are started (android_engines.cpp).
MOUNTS = {
    "neural": [
        ("/opt/m", "madeleine_ntts"),
        ("/lib", "madeleine_ntts/engine/sysroot_lib"),
        ("/opt/tfl", "common/tflite_stub"),
    ],
    "ivona": [
        ("/system", "kindle_ivona_android/sysroot/system"),
        ("/etc", "kindle_ivona_android/sysroot/etc"),
        (IVONA_VOICE_DIR, "kindle_ivona_android/voices/tts/ivona"),
        ("/opt/iv", "kindle_ivona_android/tools"),
    ],
}
TFLITE_CALLS = "common/tflite_stub/tflite_calls.h"


def sha256(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def is_elf(path: Path) -> bool:
    with path.open("rb") as f:
        return f.read(4) == b"\x7fELF"


def guest_path(engine: str, rel: str) -> str | None:
    best = None
    for guest, host in MOUNTS[engine]:
        if rel == host or rel.startswith(host + "/"):
            if best is None or len(host) > len(best[1]):
                best = (guest, host)
    if best is None:
        return None
    rest = rel[len(best[1]):].lstrip("/")
    return str(PurePosixPath(best[0]) / rest) if rest else best[0]


def voice_specific(engine: str, voice_id: str, rel: str) -> bool:
    """Libraries that differ between voices: their code is only translated if coverage reached it."""
    if engine == "ivona":
        return rel.startswith(f"{voice_files.IVONA_VOICES.as_posix()}/{voice_id}/")
    return rel.startswith("madeleine_ntts/ivonatts/") and not rel.endswith("/libtts_engine.so")


def coverage_paths(cov: Path) -> set[str]:
    paths = set()
    with cov.open(encoding="utf-8", errors="replace") as f:
        for line in f:
            if line.startswith("MAP "):
                parts = line.rstrip("\n").split(" ", 4)
                if len(parts) == 5:
                    paths.add(parts[4])
    return paths


def record_coverage(engine: str, voice_id: str, out: Path) -> Path:
    cov = out / f"coverage_{voice_id}.txt"
    script = ROOT / "tests" / "ios" / "coverage_run.py"
    corpus = ROOT / "tests" / "ios" / "corpus_a.txt"
    print(f"recording coverage for {voice_id} (Unicorn backend, this takes a while)")
    subprocess.run([sys.executable, "-I", str(script), engine, voice_id, str(corpus), str(cov)], check=True)
    return cov


def build(bundle: Path, voice_ids: list[str], covs: list[Path], out: Path, name: str | None = None) -> Path:
    """One zip for the voices (all of one engine); NAME names it, default the only voice's id."""
    if len(voice_ids) > 1 and not name:
        raise SystemExit("give --name for a build with several voices (for example neural-all)")
    name = name or voice_ids[0]
    infos = [voice_files.find_voice(bundle, v) for v in voice_ids]
    engines = {i.engine for i in infos}
    if len(engines) != 1:
        raise SystemExit("all voices of one build must use the same engine (neural or ivona)")
    engine = engines.pop()
    elf: list[str] = []
    for vid in voice_ids:
        rels = [p.as_posix() for p in voice_files.voice_files(bundle, vid)]
        elf += [r for r in rels if r not in elf and is_elf(bundle / r)]
    if not elf:
        raise SystemExit(f"no ELF files found; is {bundle} the voice bundle?")
    calls = bundle / TFLITE_CALLS
    if not calls.is_file():
        raise SystemExit(f"missing {calls}")

    covered = set()
    for c in covs:
        covered |= coverage_paths(c)
    uncovered = {
        (vid, guest_path(engine, r))
        for vid in voice_ids for r in elf
        if voice_specific(engine, vid, r) and guest_path(engine, r) not in covered
    }
    # Some Ivona voices (Silke, Sara, Charlotte, Mariana, Candela, Hindi Ira) never load their
    # libvoice_*.so. If coverage was recorded with the voice itself (other libraries of its folder
    # ran), a library it did not load is left out instead of stopping the build.
    recorded = {vid for vid in voice_ids if engine == "ivona" and any(
        p.startswith(f"{IVONA_VOICE_DIR}/{vid}/") for p in covered)}
    for vid, g in sorted(uncovered):
        if vid in recorded:
            print(f"note: {vid} did not load {g} while speaking; it is not translated", file=sys.stderr)
    missing = sorted(f"{g} ({vid})" for vid, g in uncovered if vid not in recorded)
    # A voice library none of the coverage files mention would not be translated, and the voice
    # would stop on its first sentence. (Small libraries the engine only reads may be listed too.)
    if missing:
        raise SystemExit(
            "no coverage for these libraries:\n  " + "\n  ".join(missing)
            + "\nrun again with --record-coverage, or give a coverage file recorded with that voice"
        )

    out.mkdir(parents=True, exist_ok=True)
    zpath = out / f"pollytts-engine-{name}.zip"
    manifest = {
        "format": FORMAT,
        "engine": engine,
        "voice": name,
        "voices": list(voice_ids),
        "voice_name": infos[0].name if len(infos) == 1 else name,
        "mounts": [[g, f"bundle/{h}"] for g, h in MOUNTS[engine]],
        "coverage": [f"coverage/{i:02d}_{c.name}" for i, c in enumerate(covs)],
        "tflite_calls": f"bundle/{TFLITE_CALLS}",
        # The engine files this build was made from (path in the bundle -> SHA-256). CI copies this
        # into the .ipa so add_voice.py can check that a voice uses exactly these files.
        "libraries": {r: sha256(bundle / r) for r in elf},
    }
    with zipfile.ZipFile(zpath, "w", zipfile.ZIP_DEFLATED) as z:
        z.writestr("manifest.json", json.dumps(manifest, indent=2) + "\n")
        for r in elf:
            z.write(bundle / r, f"bundle/{r}")
        z.write(calls, f"bundle/{TFLITE_CALLS}")
        for name, c in zip(manifest["coverage"], covs):
            z.write(c, name)
    return zpath


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("voices", nargs="+")
    ap.add_argument("--name", help="name of the build when it has several voices (zip pollytts-engine-NAME.zip)")
    ap.add_argument("--cov", action="append", default=[], type=Path)
    ap.add_argument("--record-coverage", action="store_true")
    ap.add_argument("--bundle", type=Path, default=ROOT / "bundle")
    ap.add_argument("--out", type=Path, default=ROOT / "ios" / "engine_inputs")
    a = ap.parse_args(argv)
    covs = list(a.cov)
    for c in covs:
        if not c.is_file():
            raise SystemExit(f"no coverage file {c}")
    if a.record_coverage:
        a.out.mkdir(parents=True, exist_ok=True)
        for v in a.voices:
            covs.append(record_coverage(voice_files.find_voice(a.bundle, v).engine, v, a.out))
    if not covs:
        raise SystemExit("give at least one --cov file or --record-coverage")
    zpath = build(a.bundle, a.voices, covs, a.out, a.name)
    print(f"wrote {zpath} ({zpath.stat().st_size / 1e6:.1f} MB)")
    return 0


if __name__ == "__main__":
    sys.exit(main())

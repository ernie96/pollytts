"""Runs aotgen on an unpacked engine inputs zip (made by ios/make_engine_inputs.py).

  python3 ios/ci/run_aotgen.py INPUTS_DIR AOTGEN OUT_DIR

Writes the translated C to OUT_DIR/<engine>/ (the layout ios/CMakeLists.txt expects in
POLLY_AOT_DIR), OUT_DIR/aot_build.json (which the workflow puts into the extension, for
add_voice.py) and prints the engine name and voice id as KEY=VALUE lines for the workflow.
"""
from __future__ import annotations

import json
import subprocess
import sys
from pathlib import Path

FORMAT = 1
# Real engines give hundreds of MB of C; an index file alone is a few KB.
MIN_TRANSLATED_BYTES = 1 << 20


def aotgen_command(inputs: Path, aotgen: Path, out: Path, manifest: dict) -> list[str]:
    engine = manifest["engine"]
    cmd = [str(aotgen), "--name", engine, "--out", str(out / engine)]
    for guest, host in manifest["mounts"]:
        cmd += ["--mount", f"{guest}={inputs / host}"]
    for cov in manifest["coverage"]:
        cmd += ["--cov", str(inputs / cov)]
    return cmd


def main(argv: list[str]) -> int:
    if len(argv) != 4:
        print(__doc__)
        return 2
    inputs, aotgen, out = Path(argv[1]), Path(argv[2]), Path(argv[3])
    manifest = json.loads((inputs / "manifest.json").read_text(encoding="utf-8"))
    if manifest.get("format") != FORMAT:
        print(f"unsupported engine inputs format {manifest.get('format')}", file=sys.stderr)
        return 1
    if manifest["engine"] not in ("neural", "ivona"):
        print(f"unknown engine {manifest['engine']}", file=sys.stderr)
        return 1
    cmd = aotgen_command(inputs, aotgen, out, manifest)
    print(" ".join(cmd), file=sys.stderr, flush=True)
    # aotgen prints statistics on stdout; keep stdout for the KEY=VALUE lines.
    subprocess.run(cmd, check=True, stdout=sys.stderr)
    c_bytes = sum(p.stat().st_size for p in (out / manifest["engine"]).glob("*.c"))
    if c_bytes < MIN_TRANSLATED_BYTES:
        print(f"aotgen wrote only {c_bytes} bytes of C; the engine's code was not translated "
              "(see the 'skipping' lines above)", file=sys.stderr)
        return 1
    build_info = {
        "format": FORMAT,
        "engine": manifest["engine"],
        "voice": manifest["voice"],
        "voice_name": manifest.get("voice_name", manifest["voice"]),
        "libraries": manifest["libraries"],
    }
    (out / "aot_build.json").write_text(json.dumps(build_info, indent=2) + "\n", encoding="utf-8")
    print(f"engine={manifest['engine']}")
    print(f"voice={manifest['voice']}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))

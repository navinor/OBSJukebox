"""Build the Geode mod, or merge the platform packages, in Geode's pinned Docker images."""

import argparse
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import sys
import zipfile

ROOT = Path(__file__).resolve().parents[1]
# Image preset and extra CMake arguments per platform; the macOS build is Apple Silicon, macOS 13+.
PLATFORMS = {
    "windows": ("win", ""),
    "macos": ("macm1", "-DCMAKE_OSX_DEPLOYMENT_TARGET=13.0"),
}
MOD = json.loads((ROOT / "mod.json").read_text(encoding="utf-8"))["id"]
PACKAGE = f"{MOD}.geode"


def docker(image, mounts, script, outputs):
    volumes = [arg for host, guest in mounts for arg in ("-v", f"{host}:{guest}")]
    # The image runs as root, and its tools fail as any other user, so on Linux its files would
    # belong to root, some readable only by root. Give them to the owner of the checkout.
    script += f' && chown -R "$(stat -c %u:%g /code)" {" ".join(outputs)}'
    command = ["docker", "run", "--rm", *volumes, "-w", "/code", image, "bash", "-c", script]
    subprocess.run(command, check=True)


def build(platform, dependencies, images):
    fetch = [str(ROOT / "scripts/fetch-dependencies.py"), "windows", "--only", "bindings"]
    subprocess.run([sys.executable, *fetch, "--destination", str(dependencies)], check=True)
    preset, extra = PLATFORMS[platform]
    out = f"build/geode-{platform}"
    cache = ROOT / "build/cpm"
    cache.mkdir(parents=True, exist_ok=True)
    # The bindings mount is read-only so the image cannot pull newer bindings than the lock pins.
    mounts = [(ROOT, "/code"), (dependencies / "bindings", "/bindings:ro"), (cache, "/cpm-cache")]
    presets = "--presets-file /docker/CMakePresets.json"
    configure = f"cmake --preset {preset} {presets} -B {out} -DOBS_JUKEBOX_QA=OFF {extra}"
    script = f"{configure} && cmake --build {out}"
    docker(images[f"geode-{platform}"], mounts, script, [out, "/cpm-cache"])
    target = ROOT / "artifacts" / platform / PACKAGE
    target.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(ROOT / out / PACKAGE, target)
    print(f"{target} SHA-256 {hashlib.sha256(target.read_bytes()).hexdigest()}")


def merge(images):
    out = ROOT / "artifacts/geode"
    out.mkdir(parents=True, exist_ok=True)
    merged = out / PACKAGE
    # geode package merge writes into its first argument and takes mod.json, about.md and the
    # logo from it.
    shutil.copyfile(ROOT / "artifacts/windows" / PACKAGE, merged)
    docker(
        images["geode-windows"],
        [(ROOT, "/code")],
        f"geode package merge artifacts/geode/{PACKAGE} artifacts/macos/{PACKAGE}",
        ["artifacts/geode"],
    )
    with zipfile.ZipFile(merged) as package:
        names = set(package.namelist())
    for entry in ("mod.json", "about.md", "logo.png", f"{MOD}.dll", f"{MOD}.dylib"):
        if entry not in names:
            raise SystemExit(f"The merged package has no {entry}.")
    digest = hashlib.sha256(merged.read_bytes()).hexdigest()
    (out / "SHA256SUMS.txt").write_text(f"{digest}  {PACKAGE}\n", encoding="ascii")
    print(f"Merged package SHA-256: {digest}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("target", choices=(*PLATFORMS, "merge"))
    parser.add_argument("--dependencies", type=Path, default=ROOT / "tools/pinned")
    args = parser.parse_args()
    images = json.loads((ROOT / "scripts/dependencies.lock.json").read_text(encoding="utf-8"))[
        "images"
    ]
    if args.target == "merge":
        merge(images)
    else:
        build(args.target, args.dependencies.resolve(), images)


if __name__ == "__main__":
    main()

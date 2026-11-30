"""Move every Geode version pin and the SDK and bindings commits to a new Geode release."""

import argparse
import json
from pathlib import Path
import re
import subprocess

# Workflows name actions by their own versions, which can match Geode's.
UNCHANGED = (
    ".github/workflows/",
    ".github/actions/",
    "vendor/",
    "src/",
    "release-notes/",
    "docs/",
    "changelog.md",
)
LOCK = "scripts/dependencies.lock.json"


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("version", help="new Geode version, without the v")
    parser.add_argument("sdk", help="commit of the Geode release tag")
    parser.add_argument("bindings", help="bindings commit the release's loader was built with")
    parser.add_argument("--root", type=Path, default=Path(__file__).resolve().parents[1])
    args = parser.parse_args()
    root, new = args.root, args.version
    old = json.loads((root / "mod.json").read_text(encoding="utf-8"))["geode"]
    pins = [(old, new), (re.escape(old), re.escape(new))]

    names = subprocess.run(
        ["git", "-C", str(root), "ls-files"], check=True, capture_output=True, text=True
    )
    for name in names.stdout.splitlines():
        path = root / name
        if name.startswith(UNCHANGED) or name == LOCK or not path.is_file():
            continue
        data = path.read_bytes()
        changed = data
        for before, after in pins:
            changed = changed.replace(before.encode(), after.encode())
        if changed != data:
            path.write_bytes(changed)
            print(f"updated {name}")

    lock_path = root / LOCK
    lock = json.loads(lock_path.read_text(encoding="utf-8"))
    lock["sources"]["geode-sdk"][1] = args.sdk
    lock["sources"]["bindings"][1] = args.bindings
    lock_path.write_text(json.dumps(lock, indent=2) + "\n", encoding="utf-8")
    print(f"pinned geode-sdk {args.sdk} and bindings {args.bindings}")


if __name__ == "__main__":
    main()

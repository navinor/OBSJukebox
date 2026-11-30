"""Point lock file assets at another release and record their new SHA-256."""

import argparse
import hashlib
import json
from pathlib import Path
import urllib.request

LOCK = Path(__file__).resolve().parent / "dependencies.lock.json"


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("old", help="version in the assets' URLs now")
    parser.add_argument("new", help="version to move them to")
    parser.add_argument("assets", nargs="+", help="asset names in the lock file")
    parser.add_argument("--lock", type=Path, default=LOCK)
    args = parser.parse_args()
    lock = json.loads(args.lock.read_text(encoding="utf-8"))
    for name in args.assets:
        asset = lock["assets"][name]
        if args.old not in asset["url"]:
            raise SystemExit(f"{name} is not at {args.old}: {asset['url']}")
        for key in ("url", "destination"):
            asset[key] = asset[key].replace(args.old, args.new)
        with urllib.request.urlopen(asset["url"]) as response:
            asset["sha256"] = hashlib.sha256(response.read()).hexdigest()
        print(f"{name}: {asset['url']} {asset['sha256']}")
    args.lock.write_text(json.dumps(lock, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()

"""bump-geode.py moves every Geode version pin and the SDK and bindings commits to a new release."""

import json
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
OLD = json.loads((ROOT / "mod.json").read_text(encoding="utf-8"))["geode"]
NEW = "9.9.9"


def git(repo, *args):
    return subprocess.run(["git", "-C", str(repo), *args], check=True, capture_output=True).stdout


class BumpGeodeTests(unittest.TestCase):
    def test_bumps_every_pin(self):
        with tempfile.TemporaryDirectory() as directory:
            repo = Path(directory)
            archive = git(ROOT, "archive", "HEAD")
            subprocess.run(["tar", "-x", "-C", str(repo)], input=archive, check=True)
            git(repo, "init", "-q")
            git(repo, "add", "-A")
            workflow = repo / ".github/workflows/native.yml"
            workflow.write_text(workflow.read_text() + f"# some-action v{OLD}\n")
            before = {
                name: (repo / name).read_bytes()
                for name in ("changelog.md", ".github/workflows/native.yml")
            }
            lock_path = repo / "scripts/dependencies.lock.json"
            assets = json.loads(lock_path.read_text(encoding="utf-8"))["assets"]

            subprocess.run(
                [
                    sys.executable,
                    str(ROOT / "scripts/bump-geode.py"),
                    NEW,
                    "a" * 40,
                    "b" * 40,
                    "--root",
                    str(repo),
                ],
                check=True,
            )

            for name in git(repo, "ls-files").decode().splitlines():
                if name.startswith(
                    (
                        ".github/workflows/",
                        ".github/actions/",
                        "vendor/",
                        "src/",
                        "release-notes/",
                        "docs/",
                    )
                ) or name in ("changelog.md", "scripts/dependencies.lock.json"):
                    continue
                data = (repo / name).read_bytes()
                for pin in (OLD, re.escape(OLD)):
                    self.assertNotIn(pin.encode(), data, name)
            self.assertEqual(
                json.loads((repo / "mod.json").read_text(encoding="utf-8"))["geode"], NEW
            )
            self.assertIn(
                f'TargetGeode = "{NEW}"'.encode(),
                (repo / "installer/windows/Program.cs").read_bytes(),
            )
            self.assertIn(
                f"$target = '{NEW}'".encode(),
                (repo / "scripts/check-geode-version.pl").read_bytes(),
            )
            lock = json.loads(lock_path.read_text(encoding="utf-8"))
            self.assertEqual(lock["sources"]["geode-sdk"][1], "a" * 40)
            self.assertEqual(lock["sources"]["bindings"][1], "b" * 40)
            self.assertEqual(lock["assets"], assets)
            for name, data in before.items():
                self.assertEqual((repo / name).read_bytes(), data, name)


if __name__ == "__main__":
    unittest.main(verbosity=2)

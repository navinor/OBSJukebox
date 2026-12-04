"""bump.py moves every pin of a Jukebox or Geode release and finds the loader's bindings commit."""

import importlib.util
import json
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location("bump", ROOT / "scripts/bump.py")
bump = importlib.util.module_from_spec(spec)
spec.loader.exec_module(bump)
NEW = "9.9.9"


def git(repo, *args):
    return subprocess.run(["git", "-C", str(repo), *args], check=True, capture_output=True).stdout


def copy_of_head(directory):
    repo = Path(directory, "repo")
    repo.mkdir()
    subprocess.run(["tar", "-x", "-C", str(repo)], input=git(ROOT, "archive", "HEAD"), check=True)
    git(repo, "init", "-q")
    git(repo, "add", "-A")
    return repo


def assert_no_pin(test, repo, old):
    git(repo, "add", "-A")
    for name in git(repo, "ls-files").decode().splitlines():
        if name.startswith(bump.UNCHANGED):
            continue
        data = (repo / name).read_bytes()
        for pin in (old, re.escape(old)):
            test.assertNotIn(pin.encode(), data, name)


class BumpTests(unittest.TestCase):
    def test_jukebox_moves_every_pin_and_the_headers(self):
        sha = "ab" * 32
        with tempfile.TemporaryDirectory() as directory:
            repo, release = copy_of_head(directory), Path(directory, "release")
            old = bump.jukebox_version(repo)
            (release / "jukebox/jukebox/nong").mkdir(parents=True)
            (release / "jukebox/jukebox/nong/nong.hpp").write_text(f"// {NEW}\n")
            (release / "jukebox/jukebox/nong/nong.cpp").write_text("// source\n")
            (release / "LICENSE").write_text("license\n")
            changelog = (repo / "changelog.md").read_bytes()
            link = (repo / "src/JukeboxLink.cpp").read_bytes()
            # Another lock pin at the same version must stay put.
            lock_path = repo / bump.LOCK
            other = json.loads(lock_path.read_text(encoding="utf-8"))["assets"]["geode-win"]["url"]
            pinned = re.search(r"/v([\d.]+)/", other)[1]
            lock_path.write_bytes(lock_path.read_bytes().replace(pinned.encode(), old.encode()))
            other = other.replace(pinned, old)

            bump.apply_jukebox(repo, NEW, release, sha)

            assert_no_pin(self, repo, old)
            self.assertIn(
                f"set(JUKEBOX_VERSION {NEW})".encode(), (repo / "CMakeLists.txt").read_bytes()
            )
            lock = json.loads(lock_path.read_text(encoding="utf-8"))
            self.assertEqual(lock["assets"]["jukebox"]["sha256"], sha)
            self.assertIn(f"/v{NEW}/", lock["assets"]["jukebox"]["url"])
            self.assertEqual(lock["assets"]["geode-win"]["url"], other)
            self.assertIn(
                sha.upper().encode(), (repo / "installer/windows/Program.cs").read_bytes()
            )
            self.assertFalse((repo / f"vendor/jukebox-{old}").exists())
            vendored = repo / f"vendor/jukebox-{NEW}"
            self.assertEqual((vendored / "jukebox/nong/nong.hpp").read_text(), f"// {NEW}\n")
            self.assertTrue((vendored / "LICENSE").is_file())
            self.assertFalse((vendored / "jukebox/nong/nong.cpp").exists())
            self.assertEqual((repo / "changelog.md").read_bytes(), changelog)
            self.assertEqual((repo / "src/JukeboxLink.cpp").read_bytes(), link)

    def test_jukebox_keeps_the_minor_floor_for_a_patch_and_moves_it_for_a_minor(self):
        with tempfile.TemporaryDirectory() as directory:
            repo = copy_of_head(directory)
            minor = bump.jukebox_version(repo).rsplit(".", 1)[0]
            for new, floor in ((f"{minor}.99", minor), (NEW, NEW.rsplit(".", 1)[0])):
                release = Path(directory, new)
                (release / "jukebox/jukebox").mkdir(parents=True)
                (release / "LICENSE").write_text("license\n")

                bump.apply_jukebox(repo, new, release, "ab" * 32)

                mod = json.loads((repo / "mod.json").read_text(encoding="utf-8"))
                self.assertEqual(mod["dependencies"]["fleym.nongd"], f">=v{floor}.0")
                self.assertIn(f"Jukebox {floor}.x", (repo / "README.md").read_text("utf-8"))
                linux = (repo / "scripts/install-linux.sh").read_text("utf-8")
                self.assertIn(re.escape(f"{floor}."), linux)
            self.assertNotIn(re.escape(f"{minor}."), linux)

    def test_geode_moves_every_pin_the_commits_and_the_images(self):
        with tempfile.TemporaryDirectory() as directory:
            repo = copy_of_head(directory)
            old = json.loads((repo / "mod.json").read_text(encoding="utf-8"))["geode"]
            workflow = repo / ".github/workflows/native.yml"
            workflow.write_text(workflow.read_text() + f"# some-action v{old}\n")
            kept = {
                name: (repo / name).read_bytes()
                for name in ("changelog.md", ".github/workflows/native.yml")
            }
            lock_path = repo / bump.LOCK
            assets = json.loads(lock_path.read_text(encoding="utf-8"))["assets"]

            digests = {"windows": "sha256:" + "c" * 64, "macos": "sha256:" + "d" * 64}
            bump.apply_geode(repo, NEW, "a" * 40, "b" * 40, digests)

            assert_no_pin(self, repo, old)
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
            self.assertEqual(
                lock["images"]["geode-windows"],
                f"ghcr.io/geode-sdk/geode:windows-{NEW}@{digests['windows']}",
            )
            self.assertEqual(
                lock["images"]["geode-macos"],
                f"ghcr.io/geode-sdk/geode:macos-{NEW}@{digests['macos']}",
            )
            self.assertEqual(lock["assets"], assets)
            for name, data in kept.items():
                self.assertEqual((repo / name).read_bytes(), data, name)

    def test_bindings_commit_is_the_one_short_commit_that_resolves(self):
        sdk = "2c0cff1" + "0" * 33
        loader = b"MZ\x00ed25519\x00junk\x002c0cff1\x00more\x00c6ebc08\x00deadbeef\x00"
        known = {"c6ebc08": "c6ebc08" + "1" * 33}
        self.assertEqual(bump.bindings_commit(loader, sdk, known.get), known["c6ebc08"])
        with self.assertRaises(SystemExit):
            bump.bindings_commit(loader, sdk, lambda short: short + "1" * 33)
        with self.assertRaises(SystemExit):
            bump.bindings_commit(loader, sdk, lambda short: None)
        # Adjacent fields share a separator, so the second must still be found.
        adjacent = b"MZ\x00ed25519\x00c6ebc08\x00"
        self.assertEqual(bump.bindings_commit(adjacent, sdk, known.get), known["c6ebc08"])

    def test_jukebox_refuses_a_release_with_a_symbolic_link(self):
        with tempfile.TemporaryDirectory() as directory:
            repo, release = copy_of_head(directory), Path(directory, "release")
            (release / "jukebox/jukebox").mkdir(parents=True)
            (release / "LICENSE").write_text("license\n")
            try:
                (release / "jukebox/jukebox/secret.hpp").symlink_to(repo / "mod.json")
            except OSError:
                self.skipTest("this system cannot create symbolic links")
            status = git(repo, "status", "--porcelain")
            with self.assertRaises(SystemExit):
                bump.apply_jukebox(repo, NEW, release, "ab" * 32)
            self.assertEqual(git(repo, "status", "--porcelain"), status)


if __name__ == "__main__":
    unittest.main(verbosity=2)

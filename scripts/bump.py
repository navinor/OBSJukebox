"""Check one dependency for a newer release and, when there is one, apply the bump for a PR.

Writes the PR's branch and title to $GITHUB_OUTPUT (and prints them) and its body to --body.
"""

import argparse
import base64
import hashlib
import io
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import urllib.error
import urllib.request
import zipfile

LOCK = "scripts/dependencies.lock.json"
# Workflows name actions by their own versions, which can match a dependency's.
UNCHANGED = (
    ".github/workflows/",
    ".github/actions/",
    "vendor/",
    "src/",
    "release-notes/",
    "docs/",
    "changelog.md",
    LOCK,
)


def run(*args):
    return subprocess.run(args, check=True, capture_output=True, text=True).stdout.strip()


def latest(repo):
    tag = run("gh", "api", f"repos/{repo}/releases/latest", "--jq", ".tag_name")
    return tag, tag.removeprefix("v")


def key(version):
    return tuple(int(part) for part in version.split("."))


def pr_exists(branch):
    count = run(
        "gh", "pr", "list", "--head", branch, "--state", "all", "--json", "number", "--jq", "length"
    )
    return count != "0"


def download(url):
    with urllib.request.urlopen(url) as response:
        return response.read()


def read_lock(root):
    return json.loads((root / LOCK).read_text(encoding="utf-8"))


def write_lock(root, lock):
    (root / LOCK).write_text(json.dumps(lock, indent=2) + "\n", encoding="utf-8")


def replace_pins(root, pins):
    names = run("git", "-C", str(root), "ls-files").splitlines()
    for name in names:
        path = root / name
        if name.startswith(UNCHANGED) or not path.is_file():
            continue
        data = path.read_bytes()
        changed = data
        for before, after in pins:
            changed = changed.replace(before.encode(), after.encode())
        if changed != data:
            path.write_bytes(changed)
            print(f"updated {name}")


def move_assets(lock, old, new, names):
    """Points lock assets at another version, records their SHA-256 and returns their bytes."""
    data = {}
    for name in names:
        asset = lock["assets"][name]
        if old not in asset["url"]:
            raise SystemExit(f"{name} is not at {old}: {asset['url']}")
        for field in ("url", "destination"):
            asset[field] = asset[field].replace(old, new)
        data[name] = download(asset["url"])
        asset["sha256"] = hashlib.sha256(data[name]).hexdigest()
        print(f"{name}: {asset['url']} {asset['sha256']}")
    return data


def apply_jukebox(root, new, release, sha):
    old = re.search(
        r"set\(JUKEBOX_VERSION (\S+)\)", (root / "CMakeLists.txt").read_text(encoding="utf-8")
    )[1]
    lock = read_lock(root)
    jukebox = lock["assets"]["jukebox"]
    replace_pins(
        root,
        [
            (old, new),
            (re.escape(old), re.escape(new)),
            (jukebox["sha256"].lower(), sha.lower()),
            (jukebox["sha256"].upper(), sha.upper()),
        ],
    )
    jukebox["url"] = jukebox["url"].replace(old, new)
    jukebox["sha256"] = sha.lower()
    write_lock(root, lock)
    shutil.rmtree(root / f"vendor/jukebox-{old}")
    vendored = root / f"vendor/jukebox-{new}"
    shutil.copytree(
        release / "jukebox/jukebox", vendored / "jukebox", ignore=shutil.ignore_patterns("*.cpp")
    )
    shutil.copy2(release / "LICENSE", vendored / "LICENSE")


def jukebox(root):
    tag, version = latest("Fleeym/jukebox")
    current = re.search(
        r"set\(JUKEBOX_VERSION (\S+)\)", (root / "CMakeLists.txt").read_text(encoding="utf-8")
    )[1]
    branch = f"jukebox/v{version}"
    if key(version) <= key(current):
        return print(f"Jukebox {current} is current (latest release {tag}).")
    if pr_exists(branch):
        return print(f"A PR for {branch} already exists.")
    with tempfile.TemporaryDirectory() as directory:
        release = Path(directory)
        run(
            "git",
            "clone",
            "--quiet",
            "--depth",
            "1",
            "--branch",
            tag,
            "https://github.com/Fleeym/jukebox.git",
            str(release),
        )
        package = download(
            f"https://github.com/Fleeym/jukebox/releases/download/{tag}/fleym.nongd.geode"
        )
        theirs = json.loads((release / "mod.json").read_text(encoding="utf-8"))
        apply_jukebox(root, version, release, hashlib.sha256(package).hexdigest())
    ours = json.loads((root / "mod.json").read_text(encoding="utf-8"))
    body = ""
    if theirs["geode"].removeprefix("v").split(".")[0] != ours["geode"].split(".")[0]:
        body += (
            f"> [!WARNING]\n> Jukebox {version} targets Geode {theirs['geode']}, but this branch"
            f" targets Geode {ours['geode']}. Port to that Geode major before merging.\n\n"
        )
    body += (
        f"Bumps Jukebox from {current} to [{tag}](https://github.com/Fleeym/jukebox/releases/tag/{tag}).\n\n"
        f"| | Jukebox {version} | OBS Jukebox |\n|---|---|---|\n"
        f"| Geode | {theirs['geode']} | {ours['geode']} |\n"
        f"| GD (Windows) | {theirs['gd']['win']} | {ours['gd']['win']} |\n"
        f"| GD (macOS) | {theirs['gd']['mac']} | {ours['gd']['mac']} |\n\n"
        "`scripts/bump.py` has moved every version and SHA-256 pin and replaced the vendored"
        " headers. Please review and test in-game before merging.\n"
    )
    return branch, f"build(deps): bump Jukebox from {current} to {version}", body


def bindings_commit(loader, sdk, resolve):
    """The loader embeds its own and its bindings' short commits; bindings is the one that
    resolves there."""
    shorts = {m.decode() for m in re.findall(rb"\x00([0-9a-f]{7})\x00", loader)} - {sdk[:7]}
    found = [full for full in map(resolve, sorted(shorts)) if full]
    if len(found) != 1:
        raise SystemExit(f"Expected one bindings commit in Geode.dll, found {found}")
    return found[0]


def resolve_bindings(short):
    try:
        return run("gh", "api", f"repos/geode-sdk/bindings/commits/{short}", "--jq", ".sha")
    except subprocess.CalledProcessError:
        return None


def image_digest(tag):
    """The index digest of a Geode image, or None while geode-docker has not published it."""
    scope = "repository:geode-sdk/geode:pull"
    token = json.loads(download(f"https://ghcr.io/token?scope={scope}"))["token"]
    request = urllib.request.Request(
        f"https://ghcr.io/v2/geode-sdk/geode/manifests/{tag}",
        method="HEAD",
        headers={
            "Authorization": f"Bearer {token}",
            "Accept": "application/vnd.oci.image.index.v1+json",
        },
    )
    try:
        with urllib.request.urlopen(request) as response:
            return response.headers["Docker-Content-Digest"]
    except urllib.error.HTTPError as error:
        if error.code == 404:
            return None
        raise


def apply_geode(root, new, sdk, bindings, digests):
    old = json.loads((root / "mod.json").read_text(encoding="utf-8"))["geode"]
    replace_pins(root, [(old, new), (re.escape(old), re.escape(new))])
    lock = read_lock(root)
    lock["sources"]["geode-sdk"][1] = sdk
    lock["sources"]["bindings"][1] = bindings
    for platform, digest in digests.items():
        lock["images"][f"geode-{platform}"] = f"ghcr.io/geode-sdk/geode:{platform}-{new}@{digest}"
    write_lock(root, lock)


def geode(root):
    tag, version = latest("geode-sdk/geode")
    current = json.loads((root / "mod.json").read_text(encoding="utf-8"))["geode"]
    branch = f"geode/v{version}"
    if key(version) <= key(current):
        return print(f"Geode {current} is current (latest release {tag}).")
    if pr_exists(branch):
        return print(f"A PR for {branch} already exists.")
    digests = {platform: image_digest(f"{platform}-{version}") for platform in ("windows", "macos")}
    if not all(digests.values()):
        return print(f"Geode {version} has no Docker images yet; the next run tries again.")
    sdk = run("gh", "api", f"repos/geode-sdk/geode/commits/{tag}", "--jq", ".sha")
    lock = read_lock(root)
    loaders = move_assets(lock, current, version, ["geode-win", "geode-mac", "resources"])
    write_lock(root, lock)
    with zipfile.ZipFile(io.BytesIO(loaders["geode-win"])) as package:
        bindings = bindings_commit(package.read("Geode.dll"), sdk, resolve_bindings)
    apply_geode(root, version, sdk, bindings, digests)

    ours = json.loads((root / "mod.json").read_text(encoding="utf-8"))["gd"]
    cmake = base64.b64decode(
        run(
            "gh",
            "api",
            f"repos/geode-sdk/geode/contents/CMakeLists.txt?ref={tag}",
            "--jq",
            ".content",
        )
    ).decode()
    theirs = {p: re.search(rf"^# {p}:\s*(\S+)", cmake, re.M)[1] for p in ("win", "mac")}
    body = ""
    if version.split(".")[0] != current.split(".")[0]:
        body += (
            f"> [!WARNING]\n> Geode {version} starts a new major version. Port the mod and"
            " installers before merging.\n\n"
        )
    if theirs != ours:
        body += (
            f"> [!WARNING]\n> Geode {version} targets a different Geometry Dash version. Update"
            " `gd` in `mod.json` and the setup’s GD check before merging.\n\n"
        )
    body += (
        f"Updates Geode from {current} to [{tag}](https://github.com/geode-sdk/geode/releases/tag/{tag}).\n\n"
        f"| | Geode {version} | OBS Jukebox |\n|---|---|---|\n"
        f"| GD (Windows) | {theirs['win']} | {ours['win']} |\n"
        f"| GD (macOS) | {theirs['mac']} | {ours['mac']} |\n"
        f"| SDK commit | `{sdk[:7]}` | |\n"
        f"| Bindings commit | `{bindings[:7]}` | |\n\n"
        "`scripts/bump.py` updates `mod.json`, the installers’ minimum Geode version, the loader"
        " bundled with Windows setup, the SDK and bindings pins, and the Docker images that build"
        " the mod.\n\n"
        f"Players will need Geode {'.'.join(version.split('.')[:2])} or a newer minor in the same"
        " major series. Build and test in game before merging.\n"
    )
    return branch, f"build(deps): bump Geode from {current} to {version}", body


def obs(root):
    tag, version = latest("obsproject/obs-studio")
    lock = read_lock(root)
    current = lock["assets"]["obs-windows"]["url"].split("/")[7]
    minor = ".".join(version.split(".")[:2])
    branch = f"obs/v{minor}"
    if key(minor) <= key(".".join(current.split(".")[:2])):
        return print(f"OBS {current} is on the latest minor (latest release {tag}).")
    if pr_exists(branch):
        return print(f"A PR for {branch} already exists.")
    move_assets(lock, current, version, ["obs-windows", "obs-mac"])
    write_lock(root, lock)
    sdk = lock["sources"]["obs-sdk"][1]
    tags = run("git", "ls-remote", "--tags", "https://github.com/obsproject/obs-studio.git")
    headers = re.search(rf"^{sdk}\trefs/tags/(\S+)\^{{}}$", tags, re.M)[1]
    body = (
        f"Updates the OBS version used in plugin CI from {current} to"
        f" [{version}](https://github.com/obsproject/obs-studio/releases/tag/{tag}).\n\n"
        f"The plugin builds against the OBS {headers} headers (`obs-sdk` in"
        f" `scripts/dependencies.lock.json`). Players need OBS {headers} or later to load the"
        " plugin.\n\n"
        "Check the release notes for `libobs` and plugin changes, then review this PR’s CI"
        " results. Close the PR if CI can stay on the current version.\n"
    )
    return branch, f"build(deps): bump CI's OBS from {current} to {version}", body


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("dependency", choices=("jukebox", "geode", "obs"))
    parser.add_argument("--body", type=Path, required=True)
    parser.add_argument("--root", type=Path, default=Path(__file__).resolve().parents[1])
    args = parser.parse_args()
    bump = {"jukebox": jukebox, "geode": geode, "obs": obs}[args.dependency](args.root)
    if not bump:
        return
    branch, title, body = bump
    args.body.write_text(body, encoding="utf-8")
    outputs = f"branch={branch}\ntitle={title}\n"
    print(outputs, end="")
    if "GITHUB_OUTPUT" in os.environ:
        with open(os.environ["GITHUB_OUTPUT"], "a", encoding="utf-8") as file:
            file.write(outputs)


if __name__ == "__main__":
    main()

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
    # A fork's PR can share the branch name, so only PRs from this repository count.
    owned = "map(select(.isCrossRepository | not)) | length"
    count = run(
        "gh",
        "pr",
        "list",
        "--head",
        branch,
        "--state",
        "all",
        "--json",
        "isCrossRepository",
        "--jq",
        owned,
    )
    return count != "0"


def download(url):
    with urllib.request.urlopen(url, timeout=60) as response:
        return response.read()


def jukebox_version(root):
    cmake = (root / "CMakeLists.txt").read_text(encoding="utf-8")
    return re.search(r"set\(JUKEBOX_VERSION (\S+)\)", cmake)[1]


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
    data = {}
    for name in names:
        asset = lock["assets"][name]
        if old not in asset["url"]:
            raise SystemExit(f"Expected version {old} in the {name} URL {asset['url']}")
        for field in ("url", "destination"):
            asset[field] = asset[field].replace(old, new)
        data[name] = download(asset["url"])
        asset["sha256"] = hashlib.sha256(data[name]).hexdigest()
        print(f"{name}: {asset['url']} {asset['sha256']}")
    return data


def apply_jukebox(root, new, release, sha):
    headers, license = release / "jukebox/jukebox", release / "LICENSE"
    # A link in the release could point at a runner file, which the PR would then publish.
    for path in (release / "mod.json", headers.parent, headers, license, *headers.rglob("*")):
        if path.is_symlink():
            raise SystemExit(f"Found a symbolic link in the Jukebox release at {path}")
    old = jukebox_version(root)
    old_minor, new_minor = old.rsplit(".", 1)[0], new.rsplit(".", 1)[0]
    lock = read_lock(root)
    jukebox = lock["assets"]["jukebox"]
    replace_pins(
        root,
        [
            (old, new),
            (re.escape(old), re.escape(new)),
            (f"{old_minor}.x", f"{new_minor}.x"),
            (re.escape(f"{old_minor}."), re.escape(f"{new_minor}.")),
            (jukebox["sha256"].lower(), sha.lower()),
            (jukebox["sha256"].upper(), sha.upper()),
        ],
    )
    mod = root / "mod.json"
    floor = f"{new_minor}.0".encode()
    mod.write_bytes(re.sub(rb'("fleym\.nongd": ">=v)[^"]*', rb"\g<1>" + floor, mod.read_bytes()))
    jukebox["url"] = jukebox["url"].replace(old, new)
    jukebox["sha256"] = sha.lower()
    write_lock(root, lock)
    shutil.rmtree(root / f"vendor/jukebox-{old}")
    vendored = root / f"vendor/jukebox-{new}"
    shutil.copytree(headers, vendored / "jukebox", ignore=shutil.ignore_patterns("*.cpp"))
    shutil.copy2(license, vendored / "LICENSE")


def jukebox(root):
    tag, version = latest("Fleeym/jukebox")
    current = jukebox_version(root)
    branch = f"jukebox/v{version}"
    if key(version) <= key(current):
        return print(f"Keeping Jukebox {current}. The latest release is {tag}.")
    if pr_exists(branch):
        return print(f"Skipping {branch} because a PR already exists.")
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
        apply_jukebox(root, version, release, hashlib.sha256(package).hexdigest())
        theirs = json.loads((release / "mod.json").read_text(encoding="utf-8"))
    ours = json.loads((root / "mod.json").read_text(encoding="utf-8"))
    body = ""
    if theirs["geode"].removeprefix("v").split(".")[0] != ours["geode"].split(".")[0]:
        body += (
            f"> [!WARNING]\n> Jukebox {version} targets Geode {theirs['geode']}."
            f" OBS Jukebox targets Geode {ours['geode']}."
            " Port the mod to Jukebox's Geode major version before merging.\n\n"
        )
    body += (
        f"Updates Jukebox from {current} to"
        f" [{tag}](https://github.com/Fleeym/jukebox/releases/tag/{tag}).\n\n"
        f"| | Jukebox {version} | OBS Jukebox |\n|---|---|---|\n"
        f"| Geode | {theirs['geode']} | {ours['geode']} |\n"
        f"| GD (Windows) | {theirs['gd']['win']} | {ours['gd']['win']} |\n"
        f"| GD (macOS) | {theirs['gd'].get('mac', 'none')} | {ours['gd']['mac']} |\n\n"
        "This PR updates all Jukebox version and SHA-256 pins and replaces the vendored headers."
        " Review the changes and test in game before merging.\n"
    )
    if key(version)[:2] == key(current)[:2]:
        body += (
            f"\nOBS Jukebox accepts every Jukebox {version.rsplit('.', 1)[0]}.x, so a header change"
            " that moves a class's fields breaks players on the other patch releases.\n"
        )
    return branch, f"build(deps): update Jukebox from {current} to {version}", body


def bindings_commit(loader, sdk, resolve):
    """The loader embeds its own and its bindings' short commits; bindings is the one that
    resolves there."""
    fields = re.findall(rb"(?<=\x00)[0-9a-f]{7}(?=\x00)", loader)
    shorts = {field.decode() for field in fields} - {sdk[:7]}
    found = [full for full in map(resolve, sorted(shorts)) if full]
    if len(found) != 1:
        raise SystemExit(f"Expected one bindings commit in Geode.dll. Found {found}.")
    return found[0]


def resolve_bindings(short):
    try:
        return run("gh", "api", f"repos/geode-sdk/bindings/commits/{short}", "--jq", ".sha")
    except subprocess.CalledProcessError as error:
        if "No commit found" in error.stdout + error.stderr:
            return None
        raise


def image_digest(tag):
    """The digest of a Geode image, or None while geode-docker has not published it."""
    scope = "repository:geode-sdk/geode:pull"
    token = json.loads(download(f"https://ghcr.io/token?scope={scope}"))["token"]
    accept = "application/vnd.oci.image.index.v1+json, application/vnd.oci.image.manifest.v1+json"
    request = urllib.request.Request(
        f"https://ghcr.io/v2/geode-sdk/geode/manifests/{tag}",
        method="HEAD",
        headers={"Authorization": f"Bearer {token}", "Accept": accept},
    )
    try:
        with urllib.request.urlopen(request, timeout=60) as response:
            digest = response.headers["Docker-Content-Digest"]
    except urllib.error.HTTPError as error:
        if error.code == 404:
            return None
        raise
    if not digest:
        raise SystemExit(f"ghcr.io returned no Docker image digest for {tag}")
    return digest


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
        return print(f"Keeping Geode {current}. The latest release is {tag}.")
    if pr_exists(branch):
        return print(f"Skipping {branch} because a PR already exists.")
    digests = {platform: image_digest(f"{platform}-{version}") for platform in ("windows", "macos")}
    if not all(digests.values()):
        return print(f"Waiting for both Geode {version} Docker images. Retrying next run.")
    sdk = run("gh", "api", f"repos/geode-sdk/geode/commits/{tag}", "--jq", ".sha")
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
    lock = read_lock(root)
    loaders = move_assets(lock, current, version, ["geode-win", "geode-mac", "resources"])
    with zipfile.ZipFile(io.BytesIO(loaders["geode-win"])) as package:
        bindings = bindings_commit(package.read("Geode.dll"), sdk, resolve_bindings)
    write_lock(root, lock)
    apply_geode(root, version, sdk, bindings, digests)

    ours = json.loads((root / "mod.json").read_text(encoding="utf-8"))["gd"]
    body = ""
    if version.split(".")[0] != current.split(".")[0]:
        body += (
            f"> [!WARNING]\n> Geode {version} moves this repo to a new major version."
            " Port the mod and installers before merging.\n\n"
        )
    if theirs != ours:
        body += (
            f"> [!WARNING]\n> Geode {version} targets a different Geometry Dash version."
            " Update `gd` in `mod.json` and the Geometry Dash check in setup before merging.\n\n"
        )
    body += (
        f"Updates Geode from {current} to"
        f" [{tag}](https://github.com/geode-sdk/geode/releases/tag/{tag}).\n\n"
        f"| | Geode {version} | OBS Jukebox |\n|---|---|---|\n"
        f"| GD (Windows) | {theirs['win']} | {ours['win']} |\n"
        f"| GD (macOS) | {theirs['mac']} | {ours['mac']} |\n"
        f"| SDK commit | `{sdk[:7]}` | |\n"
        f"| Bindings commit | `{bindings[:7]}` | |\n\n"
        "This PR updates `mod.json`, the installers' minimum Geode version, the loader bundled"
        " with Windows setup, the SDK and bindings pins, and the Docker images for building"
        " the mod.\n\n"
        f"Players need Geode {'.'.join(version.split('.')[:2])} or a later minor in the same major"
        " version. Build and test in game before merging.\n"
    )
    return branch, f"build(deps): update Geode from {current} to {version}", body


def obs(root):
    tag, version = latest("obsproject/obs-studio")
    lock = read_lock(root)
    current = lock["assets"]["obs-windows"]["url"].split("/")[7]
    minor = ".".join(version.split(".")[:2])
    branch = f"obs/v{minor}"
    if key(minor) <= key(".".join(current.split(".")[:2])):
        return print(f"OBS {current} is current by major.minor. The latest release is {tag}.")
    if pr_exists(branch):
        return print(f"Skipping {branch} because a PR already exists.")
    sdk = lock["sources"]["obs-sdk"][1]
    tags = run("git", "ls-remote", "--tags", "https://github.com/obsproject/obs-studio.git")
    match = re.search(rf"^{sdk}\trefs/tags/(\S+)\^{{}}$", tags, re.M)
    if not match:
        raise SystemExit(f"No OBS release tag matches the obs-sdk commit {sdk}")
    headers = match[1]
    move_assets(lock, current, version, ["obs-windows", "obs-mac"])
    write_lock(root, lock)
    body = (
        f"Updates OBS in plugin CI from {current} to"
        f" [{version}](https://github.com/obsproject/obs-studio/releases/tag/{tag}).\n\n"
        f"The Windows and macOS plugins build against the OBS {headers} headers"
        " (`obs-sdk` in `scripts/dependencies.lock.json`). OBS ignores the patch number when"
        " loading plugins, so those players need OBS"
        f" {'.'.join(headers.split('.')[:2])} or later. The Linux plugin builds against Ubuntu's"
        " `libobs`.\n\n"
        "Read the release notes for `libobs` and plugin changes, then review the CI results."
        " Close this PR to skip the release if CI can stay on its current OBS version.\n"
    )
    return branch, f"build(deps): update OBS in CI from {current} to {version}", body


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

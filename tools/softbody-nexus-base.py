"""Find the git commit a fork's newest Nexus release was built from.

Community Shaders builds embed `git rev-parse --short=9 HEAD` in the plugin (Plugin::BUILD_HASH). This
downloads the newest main file of a Nexus mod, takes CommunityShaders.dll out of it and returns the
embedded hash that names a commit in --repo (which must already have the fork's branches fetched).
It then compares the release's shader files with that commit, since a patch built from the commit only
fits a release whose shaders are the commit's. Downloading through the API needs a premium account;
without one it stops with an error.

Usage:
  python tools/softbody-nexus-base.py --mod-id N --repo DIR [--game skyrimspecialedition] [--output FILE]
  python tools/softbody-nexus-base.py --package DIR --repo DIR   # an installed or extracted release

Reads the API key from NEXUS_API_KEY. Prints commit, version, file name and the number of shader files
that differ from the commit as key=value lines, and appends them to --output (for GITHUB_OUTPUT).
"""

import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import urllib.request

API = "https://api.nexusmods.com/v1"


def get_json(path, key):
    request = urllib.request.Request(f"{API}/{path}", headers={
        "apikey": key, "Application-Name": "Twisted-Shaders-CI", "Application-Version": "1.0"})
    with urllib.request.urlopen(request, timeout=60) as response:
        return json.load(response)


def newest_main_file(game, mod_id, key):
    files = get_json(f"games/{game}/mods/{mod_id}/files.json?category=main", key)["files"]
    if not files:
        sys.exit(f"mod {mod_id} has no main files")
    return max(files, key=lambda f: f["uploaded_timestamp"])


def download(game, mod_id, file, key, folder):
    if not get_json("users/validate.json", key).get("is_premium"):
        sys.exit("the Nexus API key's account is not premium, so the API gives no download links")
    links = get_json(f"games/{game}/mods/{mod_id}/files/{file['file_id']}/download_link.json", key)
    archive = os.path.join(folder, file["file_name"])
    with urllib.request.urlopen(links[0]["URI"], timeout=600) as response, open(archive, "wb") as out:
        shutil.copyfileobj(response, out)
    return archive


def extract(archive, folder):
    seven = shutil.which("7z") or shutil.which("7za") or r"C:\Program Files\7-Zip\7z.exe"
    subprocess.run([seven, "x", "-y", f"-o{folder}", archive], check=True, capture_output=True)
    return folder


def find_root(package):
    """The folder holding the release's SKSE and Shaders folders, which an archive may nest."""
    for path, folders, _ in os.walk(package):
        if "SKSE" in folders and "Shaders" in folders:
            return path
    sys.exit(f"no SKSE and Shaders folders in {package}")


def shader_differences(root, repo, commit):
    """Shader files of the release that are missing from the commit or differ from it, line endings aside."""
    installed = {}
    listing = subprocess.run(["git", "-C", repo, "ls-tree", "-r", "--format=%(objectname) %(path)", commit, "--", "package/Shaders", "features"],
                             capture_output=True, text=True, check=True).stdout
    for line in listing.splitlines():
        blob, path = line.split(" ", 1)
        installed[re.sub(r"^(package|features/[^/]+)/", "", path)] = blob
    differences = []
    for path, _, files in os.walk(os.path.join(root, "Shaders")):
        for name in files:
            if not name.endswith((".hlsl", ".hlsli", ".ini")):
                continue
            relative = os.path.relpath(os.path.join(path, name), root).replace(os.sep, "/")
            blob = installed.get(relative)
            if not blob:
                differences.append(f"not in the commit: {relative}")
                continue
            expected = subprocess.run(["git", "-C", repo, "cat-file", "blob", blob], capture_output=True, check=True).stdout
            with open(os.path.join(path, name), "rb") as f:
                if f.read().replace(b"\r\n", b"\n") != expected.replace(b"\r\n", b"\n"):
                    differences.append(f"differs: {relative}")
    return differences


def embedded_commit(dll, repo):
    with open(dll, "rb") as f:
        data = f.read()
    # The hash is stored as its own null-terminated string
    candidates = dict.fromkeys(m.decode() for m in re.findall(rb"(?<![0-9a-f])([0-9a-f]{9})\x00", data))
    for short in candidates:
        result = subprocess.run(["git", "-C", repo, "rev-parse", "--verify", "--quiet", f"{short}^{{commit}}"],
                                capture_output=True, text=True)
        if result.returncode == 0:
            return result.stdout.strip()
    sys.exit(f"none of the {len(candidates)} hash-like strings in the plugin is a commit in {repo}; "
             "the release may be built from an unpushed commit")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--mod-id", type=int)
    parser.add_argument("--game", default="skyrimspecialedition")
    parser.add_argument("--package")
    parser.add_argument("--repo", required=True)
    parser.add_argument("--output")
    args = parser.parse_args()

    values = {}
    with tempfile.TemporaryDirectory() as folder:
        package = args.package
        if not package:
            key = os.environ.get("NEXUS_API_KEY") or sys.exit("NEXUS_API_KEY is not set")
            file = newest_main_file(args.game, args.mod_id, key)
            values = {"version": file["version"], "file": file["file_name"]}
            package = extract(download(args.game, args.mod_id, file, key, folder), os.path.join(folder, "release"))
        root = find_root(package)
        commit = embedded_commit(os.path.join(root, "SKSE", "Plugins", "CommunityShaders.dll"), args.repo)
        differences = shader_differences(root, args.repo, commit)
        for line in differences:
            print(line, file=sys.stderr)
        values = {"commit": commit, **values, "shader_differences": len(differences)}

    lines = [f"{name}={value}" for name, value in values.items()]
    print("\n".join(lines))
    if args.output:
        with open(args.output, "a", encoding="utf-8") as out:
            out.write("\n".join(lines) + "\n")


if __name__ == "__main__":
    main()

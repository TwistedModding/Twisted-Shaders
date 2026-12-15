"""Find the git commit a fork's newest Nexus release was built from.

Community Shaders builds embed `git rev-parse --short=9 HEAD` in the plugin (Plugin::BUILD_HASH). This
downloads the newest main file of a Nexus mod, takes CommunityShaders.dll out of it and returns the
embedded hash that names a commit in --repo (which must already have the fork's branches fetched).
Downloading through the API needs a premium account; without one it stops with an error.

Usage:
  python tools/softbody-nexus-base.py --mod-id N --repo DIR [--game skyrimspecialedition] [--output FILE]
  python tools/softbody-nexus-base.py --dll PATH --repo DIR       # resolve a DLL already on disk

Reads the API key from NEXUS_API_KEY. Prints commit, version and file name as key=value lines, and
appends them to --output (for GITHUB_OUTPUT).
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


def extract_dll(archive, folder):
    seven = shutil.which("7z") or shutil.which("7za") or r"C:\Program Files\7-Zip\7z.exe"
    subprocess.run([seven, "e", "-y", f"-o{folder}", archive, "CommunityShaders.dll", "-r"], check=True, capture_output=True)
    dll = os.path.join(folder, "CommunityShaders.dll")
    if not os.path.exists(dll):
        sys.exit("no CommunityShaders.dll in the release archive")
    return dll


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
    parser.add_argument("--dll")
    parser.add_argument("--repo", required=True)
    parser.add_argument("--output")
    args = parser.parse_args()

    values = {}
    with tempfile.TemporaryDirectory() as folder:
        dll = args.dll
        if not dll:
            key = os.environ.get("NEXUS_API_KEY") or sys.exit("NEXUS_API_KEY is not set")
            file = newest_main_file(args.game, args.mod_id, key)
            values = {"version": file["version"], "file": file["file_name"]}
            dll = extract_dll(download(args.game, args.mod_id, file, key, folder), folder)
        values = {"commit": embedded_commit(dll, args.repo), **values}

    lines = [f"{name}={value}" for name, value in values.items()]
    print("\n".join(lines))
    if args.output:
        with open(args.output, "a", encoding="utf-8") as out:
            out.write("\n".join(lines) + "\n")


if __name__ == "__main__":
    main()

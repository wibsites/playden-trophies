#!/usr/bin/env python3
"""
Compute SHA-256 of playden-trophies.elf and update repo.json for PS5 Payload Manager.
"""

import argparse
import datetime
import hashlib
import json
import os


def sha256_file(path: str) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while True:
            chunk = f.read(65536)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def main() -> None:
    parser = argparse.ArgumentParser(description="Update repo.json with release SHA-256.")
    parser.add_argument("--elf", required=True, help="Path to built playden-trophies.elf")
    parser.add_argument("--repo-json", default="repo.json", help="Path to repo.json")
    parser.add_argument("--version", required=True, help="Release version tag (e.g. v1.0.0)")
    parser.add_argument(
        "--github-repo",
        required=True,
        help="GitHub repository slug (owner/repo)",
    )
    args = parser.parse_args()

    checksum = sha256_file(args.elf)
    tag = args.version
    clean_ver = tag[1:] if tag.startswith(("v", "V")) else tag
    today = datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%d")
    download_url = (
        f"https://github.com/{args.github_repo}/releases/download/{tag}/playden-trophies.elf"
    )
    releases_url = f"https://github.com/{args.github_repo}/releases"

    with open(args.repo_json, "r", encoding="utf-8") as f:
        manifest = json.load(f)

    payloads = manifest.get("payloads", [])
    if not payloads:
        raise RuntimeError("repo.json does not contain a 'payloads' entry")

    entry = payloads[0]
    entry["version"] = clean_ver
    entry["last_update"] = today
    entry["checksum"] = checksum
    entry["url"] = download_url
    entry["source"] = releases_url
    entry["source_direct"] = download_url

    tmp_path = args.repo_json + ".tmp"
    with open(tmp_path, "w", encoding="utf-8", newline="\n") as f:
        json.dump(manifest, f, indent=2, ensure_ascii=False)
        f.write("\n")
    os.replace(tmp_path, args.repo_json)

    print(f"Updated {args.repo_json}: version={clean_ver} sha256={checksum}")


if __name__ == "__main__":
    main()

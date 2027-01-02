"""Suggest the next OTA version. --draft dispatches the existing tested build workflow."""
import argparse
import configparser
import json
import re
import subprocess

REPO = "FrostyMead/frostINK"


def run(*args):
    return subprocess.check_output(args, text=True).strip()


def version(value):
    if not re.fullmatch(r"v?\d+\.\d+\.\d+(?:\.\d+)?", value):
        raise SystemExit(f"Unrecognised firmware version: {value}")
    return tuple(map(int, value.lstrip("v").split(".")))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--draft", action="store_true", help="Queue a GitHub Actions draft build")
    args = parser.parse_args()
    config = configparser.ConfigParser(interpolation=None, strict=False)
    config.read("platformio.ini", encoding="utf-8")
    base = version(config["crossink"]["version"])
    releases = json.loads(run("gh", "api", "--paginate", "--slurp", f"repos/{REPO}/releases?per_page=100"))
    tags = [r["tag_name"] for page in releases for r in page]
    versions = [version(tag) for tag in tags if re.fullmatch(r"v?\d+\.\d+\.\d+(?:\.\d+)?", tag)]
    major, minor, patch = max([base, *versions])[:3]
    target = f"{major}.{minor}.{patch + 1}"
    branch = run("git", "branch", "--show-current")
    print(f"{REPO}  {branch}  proposed v{target}")
    if not args.draft:
        return
    if not branch or run("git", "status", "--porcelain"):
        raise SystemExit("Commit your changes and push the branch before requesting a draft.")
    remote = run("gh", "api", f"repos/{REPO}/commits/{branch}", "--jq", ".sha")
    if remote != run("git", "rev-parse", "HEAD"):
        raise SystemExit("GitHub and local HEAD differ. Sync this branch first.")
    run("gh", "workflow", "run", "release.yml", "--repo", REPO, "--ref", branch, "-f", f"version={target}")
    print(f"Draft build requested. Follow https://github.com/{REPO}/actions/workflows/release.yml")


if __name__ == "__main__":
    main()

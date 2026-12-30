#!/usr/bin/env python3
"""watch-versions: which packaged software has a newer upstream release.

Compares the recipes in recipes/*.json with the versions a WARP index carries.
It only looks: it never builds, signs or publishes anything — signing stays
with a person. Made to run on demand or from a plain cron (no CI needed):
GitHub's API allows 60 anonymous requests an hour, one recipe costs one.

    tools/watch-versions.py                           # the k1os index, all recipes
    tools/watch-versions.py --index KEYTRON https://keytron-prime.org/packages/keytron/index.json --recipes ../WARP-recipes/keytron
    tools/watch-versions.py --json --fail-on-outdated # for scripts and mail

Exit status: 0 nothing to do, 2 something is outdated (with --fail-on-outdated), 1 an error.
"""
import argparse
import glob
import json
import os
import re
import sys
import urllib.request

UA = {"User-Agent": "warp-watch-versions/1 (KEYTRON; https://github.com/KEYTRON/WARP)"}
STABLE = re.compile(r"^v?(?P<ver>\d+(?:\.\d+)+)")


def ver_key(v):
    """'1.68.1' -> (1, 68, 1); text after the numbers is kept as a tail."""
    m = re.match(r"v?(\d+(?:\.\d+)*)(.*)", v or "")
    if not m:
        return (0,), ""
    return tuple(int(x) for x in m.group(1).split(".")), m.group(2).strip()


def newer(a, b):
    """Is version a newer than b? '2.0' and '2.0.0' are the same version."""
    ka, kb = ver_key(a)[0], ver_key(b)[0]
    n = max(len(ka), len(kb))
    return ka + (0,) * (n - len(ka)) > kb + (0,) * (n - len(kb))


def stable_only(tag):
    """'v1.2.3', 'go1.27.5', 'jq-1.8.2' -> '1.2.3'-style numbers;
    pre-releases ('1.2.3-rc1', 'v27.0.0-alpha.1', 'nightly') -> None."""
    m = re.match(r"^[A-Za-z-]*v?(\d+(?:\.\d+)+)$", tag or "")
    return m.group(1) if m else None


def fetch(url, timeout):
    req = urllib.request.Request(url, headers=UA)
    with urllib.request.urlopen(req, timeout=timeout) as r:
        return r.read().decode("utf-8", "replace")


def json_path(data, path):
    """'0.version' -> data[0]['version']; a list index is a run of digits."""
    cur = data
    for part in [p for p in path.split(".") if p]:
        cur = cur[int(part)] if isinstance(cur, list) else cur[part]
    return cur


def upstream_version(recipe, timeout):
    """The newest stable upstream version a recipe points at, or None."""
    src = recipe.get("version") or {}
    kind = src.get("type")
    if kind == "github_latest_release":
        data = json.loads(fetch(f"https://api.github.com/repos/{src['repo']}/releases/latest", timeout))
        return stable_only(data.get("tag_name", ""))
    if kind == "url_json":
        data = json_path(json.loads(fetch(src["url"], timeout)), src.get("path", ""))
        if src.get("stable"):
            # a release list: the first stable entry, whatever pre-release sits on top
            for item in data if isinstance(data, list) else [data]:
                v = stable_only(str(item.get("version") if isinstance(item, dict) else item))
                if v:
                    return v
            return None
        return stable_only(str(data))
    if kind == "url_regex":
        found = re.search(src["pattern"], fetch(src["url"], timeout))
        return found.group(1) if found else None
    raise ValueError(f"unknown version source {kind!r} in {recipe.get('name')}")


def index_versions(index):
    """package -> the version the index lists as the latest."""
    pkgs = index.get("packages", {})
    return {k: v.get("version", "") for k, v in pkgs.items() if "@" not in k}


def load_index(where, timeout):
    if where.startswith(("http://", "https://")):
        return json.loads(fetch(where, timeout))
    with open(where, encoding="utf-8") as f:
        return json.load(f)


def load_recipes(directory):
    recipes = []
    # recipes/k1os/<name>.json, recipes/<any repo>/<name>.json
    for path in sorted(glob.glob(os.path.join(directory, "**", "*.json"), recursive=True)):
        try:
            with open(path, encoding="utf-8") as f:
                recipe = json.load(f)
        except ValueError as e:
            print(f"skipping {path}: not valid JSON ({e})", file=sys.stderr)
            continue
        recipe.setdefault("name", os.path.splitext(os.path.basename(path))[0])
        recipes.append(recipe)
    return recipes


def check(recipes, index, timeout, only=None):
    """One row per recipe: what the index has and what upstream offers."""
    have = index_versions(index)
    rows = []
    for r in recipes:
        name = r.get("name") or os.path.splitext(os.path.basename(r.get("_path", "")))[0]
        if only and name not in only:
            continue
        row = {"name": name, "indexed": have.get(name, "")}
        try:
            row["upstream"] = upstream_version(r, timeout) or ""
        except Exception as e:  # a dead upstream must not hide the other rows
            row["upstream"], row["error"] = "", f"{type(e).__name__}: {e}"[:160]
        if row["upstream"] and not row["indexed"]:
            row["state"] = "missing"
        elif row["upstream"] and newer(row["upstream"], row["indexed"]):
            row["state"] = "outdated"
        elif row["upstream"]:
            row["state"] = "ok"
        else:
            row["state"] = "unknown"
        rows.append(row)
    return rows


def main(argv=None):
    ap = argparse.ArgumentParser(description="Which packaged software has a newer upstream release.")
    here = os.path.dirname(os.path.abspath(__file__))
    ap.add_argument("--index", default="https://raw.githubusercontent.com/KEYTRON/K1OS/packages/index.json",
                    help="the WARP index: a file or a URL (default: K1OS/packages)")
    ap.add_argument("--recipes", default=os.path.join(here, "..", "recipes"), help="directory of <name>.json")
    ap.add_argument("--only", nargs="*", help="check just these packages")
    ap.add_argument("--timeout", type=int, default=20)
    ap.add_argument("--json", action="store_true", help="machine-readable output")
    ap.add_argument("--fail-on-outdated", action="store_true", help="exit 2 when something needs an update")
    a = ap.parse_args(argv)
    if not os.path.isdir(a.recipes):
        sys.exit(f"no recipes directory: {a.recipes}")
    recipes = load_recipes(a.recipes)
    if a.only:
        want = set(a.only)
        recipes = [r for r in recipes if (r.get("name") or "") in want]
        if not recipes:
            sys.exit("no recipe for: " + ", ".join(sorted(want)))
    try:
        index = load_index(a.index, a.timeout)
    except Exception as e:
        sys.exit(f"cannot read the index {a.index}: {e}")
    rows = check(recipes, index, a.timeout, a.only)
    if a.json:
        print(json.dumps(rows, ensure_ascii=False, indent=2))
    else:
        w = max([len(r["name"]) for r in rows] + [7])
        for r in rows:
            note = r.get("error") or {"ok": "up to date", "missing": "not in the index",
                                      "unknown": "upstream version unknown"}.get(r["state"], "update available")
            print(f"{r['name']:<{w}}  {r['indexed'] or '-':<12} -> {r['upstream'] or '?':<12} {r['state']:<8} {note}")
    if a.fail_on_outdated and any(r["state"] in ("outdated", "missing") for r in rows):
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main())

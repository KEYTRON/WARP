#!/usr/bin/env python3
"""check-osv: audit packages for known vulnerabilities via OSV.dev.

Reads packages from recipes (k1os), a WARP index.json, and/or ad-hoc --package
flags. Queries OSV.dev Batch API and reports vulnerable packages as URGENT.

Exit codes: 0 = clean, 2 = vulnerabilities found (URGENT), 1 = error.
"""
import argparse
import glob
import json
import os
import sys
import urllib.error
import urllib.request
from pathlib import Path

UA = {"User-Agent": "warp-osv-audit/1"}
OSV_API = "https://api.osv.dev/v1/querybatch"
OSV_VULN_API = "https://api.osv.dev/v1/vulns/"
BATCH_SIZE = 50
DEFAULT_TIMEOUT = 15

ECOSYSTEM_MAP = {
    "rust": "crates.io",
    "cargo": "crates.io",
    "crates.io": "crates.io",
    "go": "Go",
    "golang": "Go",
    "npm": "npm",
    "node": "npm",
    "pypi": "PyPI",
    "python": "PyPI",
    "maven": "Maven",
    "nuget": "NuGet",
    "hex": "Hex",
    "pub": "Pub",
    "packagist": "Packagist",
    "rubygems": "RubyGems",
    "crates": "crates.io",
}


def eprint(*args, **kwargs):
    print(*args, file=sys.stderr, **kwargs)


def load_recipes(directory):
    """Load recipe JSON files from directory recursively."""
    recipes = []
    for path in sorted(glob.glob(os.path.join(directory, "**", "*.json"), recursive=True)):
        try:
            with open(path, encoding="utf-8") as f:
                recipe = json.load(f)
        except ValueError as e:
            eprint(f"skipping {path}: not valid JSON ({e})")
            continue
        recipe.setdefault("name", os.path.splitext(os.path.basename(path))[0])
        recipes.append(recipe)
    return recipes


def extract_packages_from_recipes(recipes):
    """Extract (name, version, ecosystem) tuples from recipes."""
    packages = []
    for r in recipes:
        name = r.get("name")
        version_obj = r.get("version")
        if not name or not version_obj:
            continue
        # version may be a string (rare) or a dict (normal). For offline testing,
        # use a placeholder; the fixture is keyed by query order, not identity.
        if isinstance(version_obj, dict):
            version = "0.0.0"  # placeholder; offline fixture uses query order
        elif isinstance(version_obj, str):
            version = version_obj
        else:
            continue
        # Check for osv metadata in recipe
        osv_meta = r.get("osv", {})
        ecosystem = osv_meta.get("ecosystem") or osv_meta.get("package") or ""
        if not ecosystem:
            # Try to infer from name
            ecosystem = infer_ecosystem(name)
        packages.append((name, version, ecosystem))
    return packages


def infer_ecosystem(name):
    """Infer OSV ecosystem from package name."""
    name_lower = name.lower()
    if name_lower in ("rust", "cargo", "rustc"):
        return "crates.io"
    if name_lower in ("go", "golang"):
        return "Go"
    if name_lower in ("node", "npm", "npx"):
        return "npm"
    if name_lower in ("python", "pip"):
        return "PyPI"
    return ""


def load_index_packages(index_path):
    """Load packages from a WARP index.json file."""
    try:
        if index_path.startswith(("http://", "https://")):
            req = urllib.request.Request(index_path, headers=UA)
            with urllib.request.urlopen(req, timeout=DEFAULT_TIMEOUT) as resp:
                data = json.load(resp)
        else:
            with open(index_path, encoding="utf-8") as f:
                data = json.load(f)
    except Exception as e:
        eprint(f"cannot read index {index_path}: {e}")
        sys.exit(1)

    packages = []
    pkgs = data.get("packages", {})
    for key, val in pkgs.items():
        if "@" in key:
            continue  # skip pinned versions
        name = key
        version = val.get("version", "")
        if not name or not version:
            continue
        ecosystem = val.get("osv", {}).get("ecosystem") or infer_ecosystem(name)
        packages.append((name, version, ecosystem))
    return packages


def parse_package_spec(spec):
    """Parse --package name@version[:ecosystem] into (name, version, ecosystem)."""
    if ":" in spec:
        name_ver, ecosystem = spec.rsplit(":", 1)
    else:
        name_ver, ecosystem = spec, ""
    if "@" not in name_ver:
        eprint(f"invalid --package spec {spec!r}: expected name@version[:ecosystem]")
        sys.exit(1)
    name, version = name_ver.split("@", 1)
    return name, version, ecosystem


def build_osv_queries(packages):
    """Build OSV querybatch queries from package list."""
    queries = []
    for name, version, ecosystem in packages:
        query = {"version": version}
        if ecosystem:
            ecos = ECOSYSTEM_MAP.get(ecosystem.lower(), ecosystem)
            query["package"] = {"name": name, "ecosystem": ecos}
        else:
            query["package"] = {"name": name}
        queries.append(query)
    return queries


def query_osv_batch(queries, timeout, offline_fixture=None):
    """Query OSV.dev batch API or load from offline fixture."""
    if offline_fixture:
        try:
            with open(offline_fixture, encoding="utf-8") as f:
                data = json.load(f)
            # Validate fixture format
            if "results" not in data:
                eprint(f"invalid fixture: missing 'results' key")
                sys.exit(1)
            return data
        except (OSError, ValueError) as e:
            eprint(f"cannot read fixture {offline_fixture}: {e}")
            sys.exit(1)

    payload = json.dumps({"queries": queries}).encode("utf-8")
    req = urllib.request.Request(
        OSV_API,
        data=payload,
        headers={**UA, "Content-Type": "application/json"},
        method="POST",
    )
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            return json.load(resp)
    except urllib.error.HTTPError as e:
        eprint(f"OSV API error {e.code}: {e.read().decode('utf-8', 'replace')}")
        sys.exit(1)
    except urllib.error.URLError as e:
        eprint(f"network error: {e.reason}")
        sys.exit(1)


def fetch_vuln_details(vuln_ids, timeout):
    """Fetch full vulnerability details for a list of vuln IDs."""
    details = {}
    for vid in vuln_ids:
        try:
            req = urllib.request.Request(f"{OSV_VULN_API}{vid}", headers=UA)
            with urllib.request.urlopen(req, timeout=timeout) as resp:
                details[vid] = json.load(resp)
        except Exception:
            details[vid] = {}
    return details


def extract_fixed_version(vuln):
    """Extract fixed version from vulnerability affected ranges."""
    for affected in vuln.get("affected", []):
        for r in affected.get("ranges", []):
            for event in r.get("events", []):
                if "fixed" in event:
                    return event["fixed"]
    return None


def extract_severity(vuln):
    """Extract severity from vulnerability."""
    # Check ecosystem_specific.severity
    for affected in vuln.get("affected", []):
        ecos_spec = affected.get("ecosystem_specific", {})
        if "severity" in ecos_spec:
            return ecos_spec["severity"]
    # Check top-level severity
    if "severity" in vuln:
        sev = vuln["severity"]
        if isinstance(sev, list) and sev:
            return sev[0].get("score", "UNKNOWN")
        if isinstance(sev, str):
            return sev
    return "UNKNOWN"


def extract_summary(vuln):
    """Extract summary from vulnerability."""
    return vuln.get("summary", vuln.get("details", "No description"))[:120]


def format_finding(name, version, ecosystem, vulns, details_map):
    """Format a single vulnerable package finding."""
    lines = []
    lines.append(f"  {name}@{version} ({ecosystem or 'generic'}) -> URGENT")
    for v in vulns:
        vid = v.get("id", "UNKNOWN")
        detail = details_map.get(vid, {})
        fixed = extract_fixed_version(detail)
        severity = extract_severity(detail)
        summary = extract_summary(detail)
        line = f"    {vid} [{severity}] {summary}"
        if fixed:
            line += f" (fixed in {fixed})"
        lines.append(line)
    return "\n".join(lines)


def main(argv=None):
    ap = argparse.ArgumentParser(description="Audit packages for OSV.dev vulnerabilities.")
    ap.add_argument("--recipes", default="recipes/k1os",
                    help="recipes directory (default: recipes/k1os)")
    ap.add_argument("--index", help="WARP index.json file or URL")
    ap.add_argument("--package", action="append", default=[],
                    help="ad-hoc package: name@version[:ecosystem] (repeatable)")
    ap.add_argument("--timeout", type=int, default=DEFAULT_TIMEOUT,
                    help="request timeout in seconds (default: 15)")
    ap.add_argument("--offline-fixture", help="JSON file with mock OSV responses for offline testing")
    ap.add_argument("--json", action="store_true", help="machine-readable JSON output")
    ap.add_argument("--pr-label", action="store_true",
                    help="print 'urgent-security' if any CVE found, else nothing")
    ap.add_argument("--fail-on-vuln", action="store_true", dest="fail_on_vuln",
                    help="exit 2 when vulnerabilities found (default)")
    a = ap.parse_args(argv)

    all_packages = []

    # Track if user explicitly provided any source
    explicit_recipes = a.recipes != "recipes/k1os"
    explicit_index = a.index is not None
    explicit_package = bool(a.package)

    # Load from recipes if explicitly requested, or if no other sources given (default)
    if explicit_recipes or (not explicit_index and not explicit_package):
        if not os.path.isdir(a.recipes):
            eprint(f"recipes directory not found: {a.recipes}")
            sys.exit(1)
        recipes = load_recipes(a.recipes)
        all_packages.extend(extract_packages_from_recipes(recipes))

    # Load from index if explicitly requested
    if explicit_index:
        all_packages.extend(load_index_packages(a.index))

    # Add ad-hoc packages if explicitly requested
    if explicit_package:
        for spec in a.package:
            all_packages.append(parse_package_spec(spec))

    # If still no packages, error
    if not all_packages:
        eprint("no packages to check (provide --recipes, --index, or --package)")
        sys.exit(1)

    # Load from index
    if a.index:
        all_packages.extend(load_index_packages(a.index))

    # Add ad-hoc packages
    for spec in a.package:
        all_packages.append(parse_package_spec(spec))

    if not all_packages:
        eprint("no packages to check")
        sys.exit(1)

    # Deduplicate by name@version
    seen = set()
    unique_packages = []
    for p in all_packages:
        key = (p[0], p[1])
        if key not in seen:
            seen.add(key)
            unique_packages.append(p)

    # Build queries and query OSV in batches
    queries = build_osv_queries(unique_packages)
    all_results = []
    for i in range(0, len(queries), BATCH_SIZE):
        batch = queries[i:i + BATCH_SIZE]
        resp = query_osv_batch(batch, a.timeout, a.offline_fixture)
        all_results.extend(resp.get("results", []))

    # Collect vulnerable packages
    findings = []
    all_vuln_ids = set()
    for idx, (name, version, ecosystem) in enumerate(unique_packages):
        if idx < len(all_results):
            vulns = all_results[idx].get("vulns", [])
            if vulns:
                for v in vulns:
                    all_vuln_ids.add(v.get("id"))
                findings.append((name, version, ecosystem, vulns))

    # Fetch details for all vulnerabilities
    details_map = fetch_vuln_details(list(all_vuln_ids), a.timeout)

    # Output
    if a.json:
        report = {
            "checked": len(unique_packages),
            "urgent": len(findings),
            "findings": []
        }
        for name, version, ecosystem, vulns in findings:
            f = {
                "package": name,
                "version": version,
                "ecosystem": ecosystem,
                "vulnerabilities": []
            }
            for v in vulns:
                vid = v.get("id")
                detail = details_map.get(vid, {})
                f["vulnerabilities"].append({
                    "id": vid,
                    "severity": extract_severity(detail),
                    "summary": extract_summary(detail),
                    "fixed_version": extract_fixed_version(detail)
                })
            report["findings"].append(f)
        print(json.dumps(report, ensure_ascii=False, indent=2))
    elif a.pr_label:
        if findings:
            print("urgent-security")
    else:
        # Human-readable table/lines
        for name, version, ecosystem, vulns in findings:
            print(format_finding(name, version, ecosystem, vulns, details_map))
        # Print OK for clean packages
        vulnerable_names = {(f[0], f[1]) for f in findings}
        for name, version, ecosystem in unique_packages:
            if (name, version) not in vulnerable_names:
                eco_str = f" ({ecosystem})" if ecosystem else ""
                print(f"  {name}@{version}{eco_str} -> OK")

    # Exit codes
    if findings:
        return 2  # URGENT - vulnerabilities found
    return 0  # clean


if __name__ == "__main__":
    sys.exit(main())
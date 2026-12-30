# Recipes

One file per packaged program: where the version comes from, how the download
is verified, how the package is built and what license it has.
`tools/watch-versions.py` reads the `version` blocks and reports what the
index has fallen behind on.

- `k1os/` — the programs of the `k1os` repository (repacked upstream builds).

The desktop environments have their own repository (`~/git/WARP-recipes`).
When recipes outgrow this directory they move to a repository of their own;
the layout stays the same.

---

## OSV.dev Vulnerability Audit

`tools/check-osv.py` scans packaged software for known vulnerabilities via
[OSV.dev](https://osv.dev). It reads packages from recipes, a WARP `index.json`,
or ad-hoc `--package` flags, queries the OSV Batch API, and reports vulnerable
packages as `URGENT`.

### Usage

```sh
# Scan all k1os recipes (default)
tools/check-osv.py --recipes recipes/k1os

# Scan a WARP index.json (local file or URL)
tools/check-osv.py --index https://example.com/index.json

# Ad-hoc check a specific package
tools/check-osv.py --package rust@1.79.0:crates.io
tools/check-osv.py --package lodash@4.17.20:npm

# Machine-readable JSON output (for CI)
tools/check-osv.py --json

# GitHub Actions PR labeling
tools/check-osv.py --pr-label  # prints "urgent-security" if CVEs found

# Offline/CI testing with fixture (no internet)
tools/check-osv.py --recipes recipes/k1os --offline-fixture tests/fixtures/clean.json
```

### Recipe OSV Metadata

Recipes may include optional `osv` metadata to guide ecosystem mapping:

```json
{
  "name": "mypkg",
  "version": { "type": "github_latest_release", "repo": "owner/repo" },
  "osv": {
    "ecosystem": "crates.io",
    "package": "mypkg",
    "cpe": "cpe:2.3:a:vendor:mypkg:*:*:*:*:*:*:*:*"
  }
}
```

- `ecosystem` — OSV ecosystem name (`crates.io`, `Go`, `npm`, `PyPI`, `Maven`, etc.)
- `package` — Package name in that ecosystem (if different from recipe name)
- `cpe` — Optional CPE string for generic/OS packages

If `osv` is omitted, the tool infers the ecosystem from the package name
(e.g. `rust`→`crates.io`, `go`→`Go`, `node`→`npm`).

### Output Modes

| Flag | Description |
|------|-------------|
| (default) | Human-readable lines: `pkg@ver (eco) -> URGENT` with CVE/GHSA IDs, severity, summary, fixed version; clean packages show `OK` |
| `--json` | `{"checked": N, "urgent": M, "findings": [...]}` |
| `--pr-label` | Prints `urgent-security` if any vulnerability found, else nothing |

### Exit Codes

| Code | Meaning |
|------|---------|
| `0` | All checked packages clean (0 known vulnerabilities) |
| `2` | One or more vulnerabilities found (`URGENT`) |
| `1` | Usage/IO/network error |

### CI Integration Example

```yaml
# .github/workflows/osv-audit.yml
on: [pull_request]
jobs:
  osv-audit:
    runs-on: ubuntu-latest
    steps:
      - uses: actions/checkout@v4
      - name: Run OSV audit
        run: |
          LABEL=$(tools/check-osv.py --index index.json --pr-label)
          if [ -n "$LABEL" ]; then
            gh pr edit --add-label "$LABEL"
          fi
```

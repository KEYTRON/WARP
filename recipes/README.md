# Recipes

One file per packaged program: where the version comes from, how the download
is verified, how the package is built and what license it has.
`tools/watch-versions.py` reads the `version` blocks and reports what the
index has fallen behind on.

- `k1os/` — the programs of the `k1os` repository (repacked upstream builds).

The desktop environments have their own repository (`~/git/WARP-recipes`).
When recipes outgrow this directory they move to a repository of their own;
the layout stays the same.

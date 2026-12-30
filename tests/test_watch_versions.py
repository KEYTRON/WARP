#!/usr/bin/env python3
"""Unit tests for tools/watch-versions.py: no network, canned upstream answers."""
import importlib.util
import json
import os
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location("watch_versions", os.path.join(HERE, "..", "tools", "watch-versions.py"))
wv = importlib.util.module_from_spec(spec)
spec.loader.exec_module(wv)

INDEX = {"packages": {"tool": {"version": "1.2.0"}, "tool@1.1.0": {"version": "1.1.0"}, "gone": {"version": "0.9.0"}}}
RECIPES = [
    {"name": "tool", "version": {"type": "github_latest_release", "repo": "x/tool"}},
    {"name": "gone", "version": {"type": "url_json", "url": "https://example.invalid/gone.json", "path": "0.version"}},
    {"name": "new", "version": {"type": "url_regex", "url": "https://example.invalid/new.txt", "pattern": "release (\\d+\\.\\d+\\.\\d+)"}},
    {"name": "broken", "version": {"type": "github_latest_release", "repo": "x/boom"}},
]


class FakeNet:
    """Answers by URL prefix; the payloads are fixed, the network is never touched."""

    def __init__(self):
        self.calls = []
        self.answers = {
            "https://api.github.com/repos/x/tool/releases/latest": json.dumps({"tag_name": "tool-1.4.0"}),
            "https://example.invalid/gone.json": json.dumps([{"version": "v1.0.0"}]),
            "https://example.invalid/new.txt": "release notes\nrelease 2.0.1\nrelease 1.9.9\n",
            "https://api.github.com/repos/x/boom/releases/latest": OSError("boom"),
        }

    def fetch(self, url, timeout):
        self.calls.append(url)
        for prefix, body in self.answers.items():
            if url.startswith(prefix):
                if isinstance(body, Exception):
                    raise body
                return body
        raise AssertionError("unexpected request " + url)


class Parsing(unittest.TestCase):
    def test_stable_only(self):
        for tag, want in [("v1.2.3", "1.2.3"), ("go1.27.5", "1.27.5"), ("jq-1.8.2", "1.8.2"), ("1.8.2", "1.8.2"),
                          ("1.2.3-rc1", None), ("v27.0.0-alpha.0.5.0", None), ("nightly", None), ("", None), (None, None)]:
            self.assertEqual(wv.stable_only(tag), want, tag)

    def test_versions_compare_as_numbers(self):
        self.assertTrue(wv.newer("1.10.0", "1.9.0"))
        self.assertTrue(wv.newer("1.106.7", "1.68.1"))
        self.assertFalse(wv.newer("v2.0", "2.0.0"))
        self.assertFalse(wv.newer("2.0.0", "v2.0"))
        self.assertTrue(wv.newer("0.0.1", ""))
        self.assertFalse(wv.newer("1.2.3", "1.2.4"))

    def test_json_path(self):
        data = [{"version": "a", "files": [{"sha256": "x"}]}, {"version": "b"}]
        self.assertEqual(wv.json_path(data, "0.files.0.sha256"), "x")
        self.assertEqual(wv.json_path(data, "1.version"), "b")

    def test_release_list_takes_the_first_stable(self):
        net = FakeNet()
        wv.fetch = net.fetch
        src = {"name": "node", "version": {"type": "url_json", "url": "https://example.invalid/gone.json", "path": "", "stable": True}}
        wv.fetch = lambda url, timeout: json.dumps([{"version": "v27.0.0-alpha.1"}, {"version": "v26.15.1"}, {"version": "v24.0.0"}])
        self.assertEqual(wv.upstream_version(src, 5), "26.15.1")


class Check(unittest.TestCase):
    def setUp(self):
        self.net = FakeNet()
        wv.fetch = self.net.fetch

    def test_states(self):
        rows = {r["name"]: r for r in wv.check(RECIPES, INDEX, 5)}
        self.assertEqual(rows["tool"]["state"], "outdated")       # 1.2.0 -> 1.4.0
        self.assertEqual(rows["tool"]["upstream"], "1.4.0")
        self.assertEqual(rows["gone"]["state"], "outdated")       # 0.9.0 -> 1.0.0
        self.assertEqual(rows["new"]["state"], "missing")         # upstream exists, the index has none
        self.assertEqual(rows["new"]["upstream"], "2.0.1")
        self.assertEqual(rows["broken"]["state"], "unknown")
        self.assertIn("boom", rows["broken"]["error"])
        # one dead upstream must not stop the others
        self.assertEqual(len(rows), 4)

    def test_only_filters(self):
        rows = wv.check(RECIPES, INDEX, 5, only={"new"})
        self.assertEqual([r["name"] for r in rows], ["new"])

    def test_index_versions_skip_old_pins(self):
        self.assertEqual(wv.index_versions(INDEX), {"tool": "1.2.0", "gone": "0.9.0"})

    def test_recipes_load_recursively_and_skip_broken(self):
        with tempfile.TemporaryDirectory() as d:
            os.makedirs(os.path.join(d, "repo"))
            with open(os.path.join(d, "repo", "a.json"), "w") as f:
                json.dump({"version": {"type": "url_regex", "url": "u", "pattern": "x"}}, f)
            with open(os.path.join(d, "repo", "b.json"), "w") as f:
                f.write("{not json")
            recipes = wv.load_recipes(d)
        self.assertEqual([r["name"] for r in recipes], ["a"])     # the name comes from the file name

    def test_exit_code_and_json(self):
        with tempfile.TemporaryDirectory() as d:
            os.makedirs(os.path.join(d, "recipes"))
            with open(os.path.join(d, "recipes", "tool.json"), "w") as f:
                json.dump(RECIPES[0], f)
            with open(os.path.join(d, "index.json"), "w") as f:
                json.dump(INDEX, f)
            self.assertEqual(wv.main(["--index", os.path.join(d, "index.json"), "--recipes", os.path.join(d, "recipes")]), 0)
            self.assertEqual(wv.main(["--index", os.path.join(d, "index.json"), "--recipes", os.path.join(d, "recipes"),
                                      "--fail-on-outdated"]), 2)


if __name__ == "__main__":
    unittest.main()

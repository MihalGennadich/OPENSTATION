import json
import os
import unittest
import sys
import tempfile
from pathlib import Path
from unittest.mock import patch

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(ROOT, "scripts"))

import build_plugins_index as bpi  # noqa: E402

LEGACY_REMOVED_IDS = {
    "cinema-ambilight",
    "crypto-rates",
    "telegram-notifier",
    "webhook-automations",
    "wol-pc",
}


class PluginsCatalogTests(unittest.TestCase):
    def test_published_index_matches_manifests(self):
        expected = bpi.build_index()
        ids = [p["id"] for p in expected["plugins"]]
        self.assertEqual(ids, ["alerts", "dsp", "live-personas"])
        self.assertTrue(expected["plugins"][0]["builtin"])
        self.assertEqual(expected["plugins"][0]["uiMode"], "alerts")
        by_id = {p["id"]: p for p in expected["plugins"]}
        self.assertEqual(by_id["dsp"]["uiMode"], "dsp")
        self.assertEqual(by_id["live-personas"]["uiMode"], "personas")
        self.assertEqual(by_id["live-personas"]["apiVersion"], 3)
        self.assertIn("assistant.profile", by_id["live-personas"]["permissions"])
        self.assertIn("http.route", by_id["alerts"]["permissions"])
        self.assertEqual(expected["schemaVersion"], 2)

        for legacy_id in LEGACY_REMOVED_IDS:
            self.assertFalse(os.path.exists(os.path.join(bpi.PLUGINS_DIR, legacy_id)))

        with open(bpi.INDEX_PATH, "r", encoding="utf-8") as f:
            actual = json.load(f)
        self.assertEqual(actual, expected)

    def test_plugin_ids_and_tool_names_unique(self):
        index = bpi.build_index()
        ids = [p["id"] for p in index["plugins"]]
        self.assertEqual(len(ids), len(set(ids)))
        all_tools = []
        for p in index["plugins"]:
            all_tools.extend(p["tools"])
        self.assertEqual(len(all_tools), len(set(all_tools)))


class LocalUnreleasedCatalogTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        patched = patch.object(bpi, "PLUGINS_DIR", str(self.root))
        patched.start()
        self.addCleanup(patched.stop)

    def manifest(self, pid, **overrides):
        folder = self.root / pid
        folder.mkdir(exist_ok=True)
        data = {"id": pid, "name": pid, "version": "1.0.0", "description": "fixture", "tools": []}
        data.update(overrides)
        (folder / "plugin.json").write_text(json.dumps(data), encoding="utf-8")

    def exclusion(self, **overrides):
        row = {"id": "local-demo", "version": "1.0.0", "status": "unreleased",
               "manifestPath": "local-demo/plugin.json"}
        row.update(overrides)
        return row

    def local(self, rows):
        (self.root / "local-unreleased.json").write_text(json.dumps({"plugins": rows}), encoding="utf-8")

    def test_only_explicit_local_sources_are_excluded(self):
        self.manifest("local-demo")
        self.manifest("published-demo")
        self.local([self.exclusion()])
        self.assertEqual([x["id"] for x in bpi.build_index()["plugins"]], ["published-demo"])

    def test_absent_local_document_preserves_default_discovery(self):
        self.manifest("published-demo")
        self.assertEqual([x["id"] for x in bpi.build_index()["plugins"]], ["published-demo"])

    def test_local_manifest_validation_cannot_be_bypassed(self):
        self.manifest("local-demo", tools=[{"name": "fixture", "runner": {"type": "invalid"}}])
        self.local([self.exclusion()])
        with self.assertRaisesRegex(ValueError, "invalid runner"):
            bpi.build_index()

    def test_local_payload_hash_is_still_checked(self):
        self.manifest("local-demo", files=[{"path": "payload.txt", "sha256": "0" * 64}])
        (self.root / "local-demo" / "payload.txt").write_text("fixture", encoding="utf-8")
        self.local([self.exclusion()])
        with self.assertRaisesRegex(ValueError, "sha256 mismatch"):
            bpi.build_index()

    def test_release_urls_and_hashes_are_rejected(self):
        self.manifest("local-demo")
        for key in ("url", "manifestUrl", "sha256", "manifestSha256"):
            with self.subTest(field=key):
                self.local([self.exclusion(**{key: "unverified"})])
                with self.assertRaisesRegex(ValueError, "release URLs/hashes"):
                    bpi.build_index()

    def test_duplicate_or_foreign_manifest_path_is_rejected(self):
        self.manifest("local-demo")
        for rows in ([self.exclusion(), self.exclusion()],
                     [self.exclusion(manifestPath="../published-demo/plugin.json")]):
            with self.subTest(rows=rows):
                self.local(rows)
                with self.assertRaises(ValueError):
                    bpi.build_index()

    def test_missing_local_manifest_is_an_error(self):
        self.local([self.exclusion()])
        with self.assertRaisesRegex(ValueError, "manifests not found"):
            bpi.build_index()

    def test_version_mismatch_is_an_error(self):
        self.manifest("local-demo")
        self.local([self.exclusion(version="2.0.0")])
        with self.assertRaisesRegex(ValueError, "version mismatch"):
            bpi.build_index()

    def test_builtin_release_cannot_be_hidden_as_local(self):
        self.manifest("local-demo", builtin=True)
        self.local([self.exclusion()])
        with self.assertRaisesRegex(ValueError, "built-in release exclusion"):
            bpi.build_index()


if __name__ == "__main__":
    unittest.main()

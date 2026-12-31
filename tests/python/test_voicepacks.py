"""Offline tests for tools/voicepacks.py (classic eSpeak data asset)."""
from __future__ import annotations

import hashlib
import json
import shutil
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO_ROOT / "tools"))
import voicepacks as vp  # noqa: E402

EXPECTED_SHA = "08b56656b6ea1b39baca3ce74a32c2cc6e3a690a7349a6f62aa1524e2498c2bb"
EXPECTED_SIZE = 1158638
SOURCE_URL = "https://snapshot.debian.org/package/espeak/1.48.15+dfsg-4/"
SOURCE_REV = "1.48.15+dfsg-4"


class VoicepacksTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls._tmp_ctx = tempfile.TemporaryDirectory(prefix="vp-test-", dir=str(REPO_ROOT / "tmp"))
        cls.tmp = Path(cls._tmp_ctx.name)
        cls.out = cls.tmp / "out"
        cls.manifest = vp.build_asset(
            input_path=REPO_ROOT / "upstream" / "espeak",
            out_dir=cls.out,
            manifest_out=None,
            asset_version="1.0.1",
            source_url=SOURCE_URL,
            source_revision=SOURCE_REV,
            license_overrides={},
            dry_run=False,
        )

    @classmethod
    def tearDownClass(cls):
        cls._tmp_ctx.cleanup()

    def test_build_matches_catalog_asset(self):
        archive = self.out / "espeak-data-1.0.1.tar.gz"
        self.assertEqual(archive.stat().st_size, EXPECTED_SIZE)
        self.assertEqual(hashlib.sha256(archive.read_bytes()).hexdigest(), EXPECTED_SHA)
        asset = self.manifest["assets"][0]
        self.assertEqual(asset["id"], "espeak-data")
        self.assertEqual(asset["install_path"], "espeak-data")
        self.assertEqual(asset["license"], "GPL-3.0-or-later")
        self.assertEqual(asset["files"], 275)
        self.assertEqual(asset["bytes"], 2144631)
        self.assertEqual(self.manifest["source_url"], SOURCE_URL)
        self.assertEqual(self.manifest["source_revision"], SOURCE_REV)
        self.assertEqual(
            self.manifest["source_input_sha256"],
            "465850c04372b8bee956d933b321ba2d56779defed44d705e56ffb6327e6e551",
        )

    def test_deterministic_rebuild(self):
        out2 = self.tmp / "out2"
        vp.build_asset(
            input_path=REPO_ROOT / "upstream" / "espeak",
            out_dir=out2,
            manifest_out=None,
            asset_version="1.0.1",
            source_url=SOURCE_URL,
            source_revision=SOURCE_REV,
            license_overrides={},
            dry_run=False,
        )
        self.assertEqual(
            (self.out / "espeak-data-1.0.1.tar.gz").read_bytes(),
            (out2 / "espeak-data-1.0.1.tar.gz").read_bytes(),
        )

    def test_release_package_and_verify(self):
        rel = self.tmp / "release"
        vp.build_release(out_dir=self.out, release_dir=rel, tag="voicepacks-v1",
                         asset_version="1.0.1")
        names = sorted(p.name for p in rel.iterdir())
        self.assertEqual(
            names,
            sorted([
                "SHA256SUMS",
                "espeak-data-1.0.1.manifest.json",
                "espeak-data-1.0.1.tar.gz",
                "espeak-data-1.0.1.tar.gz.sha256",
                "espeak-data-manifest.json",
                "voicepacks-manifest.json",
            ]),
        )
        self.assertEqual(
            (rel / "espeak-data-1.0.1.tar.gz.sha256").read_text(encoding="ascii"),
            f"{EXPECTED_SHA}  espeak-data-1.0.1.tar.gz\n",
        )
        combined = json.loads((rel / "voicepacks-manifest.json").read_text())
        self.assertEqual(combined["engine"], "espeak")
        self.assertEqual(combined["tag"], "voicepacks-v1")
        self.assertEqual(combined["asset_version"], "1.0.1")
        self.assertEqual(combined["assets"][0]["sha256"], EXPECTED_SHA)
        self.assertEqual(
            combined["source_url"],
            "https://github.com/Ravino/voicego-engine-espeak/releases/tag/voicepacks-v1",
        )
        self.assertEqual(combined["source_revision"], "voicepacks-v1")
        self.assertEqual(combined["build_recipe"], "espeak-voice-pack-release-v1")
        per_asset = json.loads((rel / "espeak-data-1.0.1.manifest.json").read_text())
        self.assertEqual(per_asset["source_revision"], "voicepacks-v1")
        self.assertEqual(per_asset["build_recipe"], "espeak-voice-pack-release-v1")
        cat = json.loads((rel / "espeak-data-manifest.json").read_text())["assets"][0]
        self.assertEqual(cat["source_revision"], "1.48.15+dfsg-4")
        self.assertEqual(cat["build_recipe"], "espeak-classic-data-build-v1")
        res = vp.verify_release(rel, expected_version="1.0.1",
                                rebuild_input=REPO_ROOT / "upstream" / "espeak")
        self.assertTrue(res["ok"])
        self.assertEqual(res["sha256"], EXPECTED_SHA)

    def test_verify_rejects_tampering(self):
        rel = self.tmp / "release-tamper"
        vp.build_release(out_dir=self.out, release_dir=rel, tag="voicepacks-v1",
                         asset_version="1.0.1")
        original = (rel / "espeak-data-1.0.1.tar.gz").read_bytes()
        (rel / "espeak-data-1.0.1.tar.gz").write_bytes(original + b"x")
        with self.assertRaises(vp.DataAssetError):
            vp.verify_release(rel)
        (rel / "espeak-data-1.0.1.tar.gz").write_bytes(original)
        sums = rel / "SHA256SUMS"
        lines = sums.read_text().splitlines()
        sums.write_text("\n".join(lines[1:]) + "\n")
        with self.assertRaises(vp.DataAssetError):
            vp.verify_release(rel)

    def test_validate_layout_rejects_missing_voice_dir(self):
        src = self.tmp / "bad-espeak-data"
        shutil.copytree(REPO_ROOT / "upstream" / "espeak" / "espeak-data", src)
        shutil.rmtree(src / "voices")
        with self.assertRaises(vp.DataAssetError):
            vp.validate_espeak_data(src)

    def test_scan_no_changes_and_change_detection(self):
        lock = REPO_ROOT / "upstream-data.lock.json"
        allow = REPO_ROOT / "configs" / "voicepacks-allowlist.json"
        res = vp.scan(lock, allow, REPO_ROOT)
        self.assertFalse(res["changed"])
        self.assertEqual(res["status"], "no-changes")
        lock2 = self.tmp / "lock.json"
        doc = json.loads(lock.read_text())
        doc["source"]["source_input_sha256"] = "0" * 64
        lock2.write_text(json.dumps(doc))
        res2 = vp.scan(lock2, allow, REPO_ROOT)
        self.assertTrue(res2["changed"])
        doc = json.loads(lock.read_text())
        doc["assets"][0]["id"] = "not-allowlisted"
        lock3 = self.tmp / "lock-bad.json"
        lock3.write_text(json.dumps(doc))
        with self.assertRaises(vp.DataAssetError):
            vp.scan(lock3, allow, REPO_ROOT)


if __name__ == "__main__":
    unittest.main()

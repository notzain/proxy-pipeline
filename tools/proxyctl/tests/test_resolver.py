import os
from pathlib import Path
import tempfile
import unittest

from tools.proxyctl.core.resolver import ResolutionError, resolve_bin_dir


class TestResolver(unittest.TestCase):
    def setUp(self):
        self.temp_dir = tempfile.TemporaryDirectory()
        self.tmp_path = Path(self.temp_dir.name)

    def tearDown(self):
        self.temp_dir.cleanup()

    def test_resolve_explicit_bin_dir(self):
        target = self.tmp_path / "custom_bin"
        res = resolve_bin_dir(bin_dir=str(target), repo_root=self.tmp_path)
        self.assertEqual(res, target.resolve())

    def test_resolve_explicit_preset(self):
        res = resolve_bin_dir(preset="debug", repo_root=self.tmp_path)
        self.assertEqual(res, (self.tmp_path / "build" / "debug" / "bin").resolve())

    def test_resolve_env_bin_dir(self):
        custom = self.tmp_path / "env_bin"
        env = {"PROXY_BIN_DIR": str(custom)}
        res = resolve_bin_dir(repo_root=self.tmp_path, environ=env)
        self.assertEqual(res, custom.resolve())

    def test_resolve_env_preset(self):
        env = {"PROXY_PRESET": "release"}
        res = resolve_bin_dir(repo_root=self.tmp_path, environ=env)
        self.assertEqual(res, (self.tmp_path / "build" / "release" / "bin").resolve())

    def test_precedence_flag_over_env(self):
        env = {"PROXY_PRESET": "debug", "PROXY_BIN_DIR": "/some/env/bin"}
        res = resolve_bin_dir(preset="release", repo_root=self.tmp_path, environ=env)
        self.assertEqual(res, (self.tmp_path / "build" / "release" / "bin").resolve())

    def test_strict_error_when_nothing_provided(self):
        with self.assertRaises(ResolutionError) as ctx:
            resolve_bin_dir(repo_root=self.tmp_path, environ={})
        self.assertIn("No build preset or binary directory specified", str(ctx.exception))


if __name__ == "__main__":
    unittest.main()

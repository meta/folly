# Copyright (c) Meta Platforms, Inc. and affiliates.
#
# This source code is licensed under the MIT license found in the
# LICENSE file in the root directory of this source tree.

import os
import unittest
from pathlib import Path
from unittest.mock import patch

from .. import buildopts
from ..envfuncs import Env
from ..getdeps_platform import HostType
from ..load import ManifestLoader
from ..manifest import ManifestParser


class GleanBuildEnvironmentTest(unittest.TestCase):
    def build_env(
        self, project: str, *, fbsource: bool = True, archive: str | None = None
    ) -> Env:
        root = self._scratch_path
        repo = (root, "fbsource") if fbsource else (root, "glean")
        with patch.object(buildopts, "detect_project", return_value=repo):
            opts = buildopts.BuildOptions(
                fbcode_builder_dir=root, scratch_dir=root, host_type=HostType("linux")
            )
        loader = ManifestLoader(opts)
        manifest = ManifestParser(project, f"[manifest]\nname = {project}\n")
        env = Env({} if archive is None else {"M4_SOURCE_ARCHIVE": archive})
        with patch.dict(os.environ, {"GETDEPS_HG_REPO_DATA": "test-rev\n0 0"}):
            return opts.compute_env_for_install_dirs(
                loader, [], loader.ctx_gen.get_context(project), env, manifest
            )

    def setUp(self) -> None:
        self._scratch_path = os.fspath(Path.cwd())

    def test_fbsource_glean_uses_checkout_archive(self) -> None:
        env = self.build_env("glean")
        self.assertEqual(
            env["M4_SOURCE_ARCHIVE"],
            os.fspath(Path(self._scratch_path, "third-party/m4/1.4.21/source.tar.gz")),
        )

    def test_explicit_archive_is_preserved(self) -> None:
        env = self.build_env("glean", archive="/user supplied/m4.tar.gz")
        self.assertEqual(env["M4_SOURCE_ARCHIVE"], "/user supplied/m4.tar.gz")

    def test_external_glean_and_other_fbsource_projects_are_unchanged(self) -> None:
        self.assertNotIn("M4_SOURCE_ARCHIVE", self.build_env("glean", fbsource=False))
        self.assertNotIn("M4_SOURCE_ARCHIVE", self.build_env("hsthrift"))

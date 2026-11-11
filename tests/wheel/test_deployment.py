"""Unsupported native deployment targets fail at the ordinary CMake entry point."""
import os
from pathlib import Path
import subprocess
import sys

import pytest


@pytest.mark.skipif(sys.platform != "darwin", reason="requires native Apple CMake")
@pytest.mark.parametrize("setting", ["cache", "environment"])
def test_macos_rejects_unsupported_target(tmp_path, setting):
    root = Path(__file__).resolve().parents[2]
    subprocess.run([
        "uv", "run", "--no-project", "--python", sys.executable, "python",
        str(root / "scripts/workspace.py"), "check", "--root", str(root),
    ], check=True)
    env = os.environ.copy()
    env.pop("MACOSX_DEPLOYMENT_TARGET", None)
    command = ["cmake", "-S", str(root), "-B", str(tmp_path / "build"),
               "-G", "Ninja", "-DBUILD_TESTING=OFF"]
    if setting == "cache":
        command += ["-DCMAKE_OSX_DEPLOYMENT_TARGET=14.0"]
    else:
        env["MACOSX_DEPLOYMENT_TARGET"] = "14.0"
    result = subprocess.run(command, env=env, capture_output=True, text=True, timeout=60)
    assert result.returncode != 0, result.stdout + result.stderr
    assert "Quixote requires macOS 15.0 or newer" in result.stderr

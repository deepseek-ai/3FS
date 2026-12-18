import subprocess
from pathlib import Path

import pytest

from src.model.blocksdesign_r import _rscript, blocksdesign_search


INSTALLER = Path(__file__).resolve().parents[1] / "scripts/install_r_deps.sh"


def test_rscript_lookup(tmp_path, monkeypatch):
  monkeypatch.setenv("HOME", str(tmp_path))
  monkeypatch.setenv("PATH", str(tmp_path))
  monkeypatch.delenv("RSCRIPT", raising=False)

  def check():
    return subprocess.run(["/bin/bash", INSTALLER, "--check"], capture_output=True, text=True)

  # Checking an unconfigured host must not trigger a download or installation.
  assert check().returncode == 1
  assert not list(tmp_path.iterdir())
  with pytest.raises(RuntimeError, match="install_r_deps.sh"):
    blocksdesign_search(9, 12, 4, 3)

  local = tmp_path / ".local/share/data_placement/R/bin/Rscript"
  override = tmp_path / "custom Rscript"
  for executable in (local, tmp_path / "Rscript", override):
    executable.parent.mkdir(parents=True, exist_ok=True)
    executable.write_text('#!/bin/sh\n[ "$1" = --vanilla ] && [ "$2" = -e ]\n')
    executable.chmod(0o755)
    if executable == override:
      monkeypatch.setenv("RSCRIPT", str(override))
    assert _rscript() == str(executable)
    result = check()
    assert result.returncode == 0
    assert str(executable) in result.stdout

  # A broken override must not silently fall back to a different installation.
  monkeypatch.setenv("RSCRIPT", str(tmp_path / "missing"))
  assert check().returncode == 1
  with pytest.raises(RuntimeError, match="missing"):
    blocksdesign_search(9, 12, 4, 3)

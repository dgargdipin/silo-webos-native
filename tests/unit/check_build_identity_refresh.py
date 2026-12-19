#!/usr/bin/env python3
"""Verify full/dirty stamp transitions without reconfiguring a repository."""
from pathlib import Path
import subprocess
import sys
import tempfile


def main(cmake, git):
    writer = Path(__file__).resolve().parents[2] / "cmake/WriteBuildIdentity.cmake"
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        repo = root / "source"
        repo.mkdir()
        hooks = root / "empty-hooks"
        hooks.mkdir()
        output = root / "build" / "silo_build_identity.hpp"
        command = [cmake, f"-DSILO_SOURCE_DIR={repo}", f"-DSILO_GIT={git}",
                   f"-DSILO_IDENTITY_HEADER={output}", "-P", str(writer)]

        def git_run(*args):
            return subprocess.run([git, "-c", f"core.hooksPath={hooks}",
                                   "-c", "user.name=Silo Test",
                                   "-c", "user.email=silo-test@example.invalid", *args],
                                  cwd=repo, check=True, text=True, capture_output=True).stdout.strip()

        def stamp():
            subprocess.run(command, check=True)
            return output.read_text(encoding="utf-8")

        def expect(text, sha, dirty):
            assert f'commit[] = "{sha}";' in text, text
            assert f"dirty = {int(dirty)};" in text, text

        expect(stamp(), "unknown", True)
        git_run("init", "--quiet")
        source = repo / "fixture.txt"
        source.write_text("initial\n", encoding="utf-8")
        git_run("add", "fixture.txt")
        git_run("commit", "--quiet", "--no-gpg-sign", "-m", "first")
        first = git_run("rev-parse", "HEAD")
        expect(stamp(), first, False)
        mtime = output.stat().st_mtime_ns
        expect(stamp(), first, False)
        assert output.stat().st_mtime_ns == mtime, "unchanged stamp invalidated compilation"
        source.write_text("edited\n", encoding="utf-8")
        expect(stamp(), first, True)
        git_run("add", "fixture.txt")
        expect(stamp(), first, True)
        git_run("commit", "--quiet", "--no-gpg-sign", "-m", "second")
        second = git_run("rev-parse", "HEAD")
        assert first != second
        expect(stamp(), second, False)
        (repo / "untracked").touch()
        expect(stamp(), second, True)


if __name__ == "__main__":
    main(*sys.argv[1:])

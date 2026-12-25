#!/usr/bin/env python3
"""Exercise rollback and WAL recovery through a launched SQLite program."""

from contextlib import contextmanager
import json
import os
from pathlib import Path
import selectors
import shutil
import signal
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SCRIPT = ROOT / "tests"
GRANT = "Foreign=hirsel.ai/sqlite@1/sqlite/Sqlite"


@contextmanager
def locked(exe, mode):
    with subprocess.Popen([exe, mode], cwd=exe.parent, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as child:
        try:
            with selectors.DefaultSelector() as selector:
                selector.register(child.stdout, selectors.EVENT_READ)
                assert selector.select(15), f"{mode}: no lock signal"
                assert child.stdout.readline() == b"locked\n", mode
            yield child
        finally:
            child.stdin.close()
            if mode != "wal-holder" or child.poll() is None:
                try:
                    assert child.wait(timeout=15) == 0, mode
                except subprocess.TimeoutExpired:
                    child.kill()
                    child.wait()
                    raise


def recovery(exe, directory, preload, env_name):
    db = directory / "a.db"
    shm = directory / "a.db-shm"
    journal = directory / "a.db-journal"
    alias = directory / "b.db"

    def run(mode, env=None):
        subprocess.run([exe, mode], cwd=exe.parent, check=True, env=env, timeout=15)

    baseline = db.read_bytes()
    with locked(exe, "holder"):
        run("compete")
    run("read-only")
    assert db.read_bytes() == baseline
    assert list(directory.iterdir()) == [db]

    fixtures = exe.parent / "journals"
    fixtures.mkdir()
    (fixtures / "baseline").write_bytes(baseline)
    subprocess.run([exe.parent / "generate-journal"], cwd=fixtures, check=True)
    journal.write_bytes((fixtures / "control").read_bytes())
    run("read")
    assert not journal.exists(), "control journal must be recovered"
    refused = (fixtures / "refused").read_bytes()
    journal.write_bytes(refused)
    run("hot-journal")
    assert journal.read_bytes() == refused
    assert db.read_bytes() == baseline
    journal.unlink()

    alias.hardlink_to(db)
    run("hard-link")
    alias.unlink()
    run("sync", os.environ | {env_name: str(preload)})
    assert db.read_bytes() == baseline
    journal.unlink(missing_ok=True)

    run("wal")
    with locked(exe, "wal-holder") as child:
        # The holder committed a WAL frame before giving the lock signal.
        assert shm.is_file()
        command = subprocess.check_output(["ps", "-o", "comm=", "-p", str(child.pid)], text=True)
        assert Path(command.strip()).name == exe.name, command
        child.kill()
        assert child.wait() == -signal.SIGKILL
    assert shm.is_file(), "the killed connection must leave its shared index behind"
    shm.write_bytes(bytes([255]) * 32768)
    with shm.open("rb") as stale:
        run("read")
        # Keep the old inode open even if the recovered connection unlinks it.
        index = stale.read()
    assert not index or index[-1] == 0, "stale WAL index survived recovery"


def fresh_random(compiler):
    output = subprocess.check_output(
        [compiler, "test", ".", "--frozen", "--rerun", "--test-timeout", "300", "-j", "2",
         "--all", "--grant", GRANT, "--grant", "Tasks", "--grant", "Stdout", "--grant", "Fs",
         "--filter", "fl10_random", "--json"], cwd=ROOT, text=True,
    )
    test, = json.loads(output)["result"]["tests"]
    assert test["source"] == "executed" and test["stdout"], test
    return test["stdout"]


def build_approved(compiler, *args):
    probe = subprocess.run(
        [compiler, "build", *args, "--json"],
        cwd=ROOT, text=True, capture_output=True,
    )
    if probe.returncode == 0:
        return
    payload = json.loads(probe.stdout)
    assert payload.get("error", {}).get("code") == "approval_required", (
        probe.stdout + probe.stderr
    )
    review = payload["result"]["review"]
    asked = review["asked"]
    assert len(asked) == 1 and asked[0]["kind"] == "Foreign" and any(
        fact["name"] == "interface"
        and fact["value"] == "hirsel.ai/sqlite@1/sqlite/Sqlite"
        for fact in asked[0]["facts"]
    ), review
    subprocess.run(
        [compiler, "build", *args, "--approve", review["digest"]],
        cwd=ROOT, check=True,
    )


def main():
    compiler = os.environ.get("HIRSEL", "hirsel")
    cc = shutil.which(os.environ.get("CC", "clang"))
    assert cc, "clang is required for the sync fault injection"
    darwin = sys.platform == "darwin"
    env_name = "DYLD_INSERT_LIBRARIES" if darwin else "LD_PRELOAD"
    fault = SCRIPT / ("sync_fault_darwin.c" if darwin else "sync_fault_linux.c")
    with tempfile.TemporaryDirectory(dir=ROOT, prefix="sqlite-recovery-") as work:
        root = Path(work)
        preload = root / "sync-fault.so"
        subprocess.run(
            [cc, "-shared", "-fPIC", fault, "-o", preload], check=True
        )
        directory = root / "direct"
        directory.mkdir()
        exe = root / "sqlite-direct"
        subprocess.run(
            [compiler, "build", "tests/journal", "--frozen", "--dir", ".",
             "-o", (root / "generate-journal").relative_to(ROOT)],
            cwd=ROOT, check=True,
        )
        build_approved(
            compiler, "tests", "--frozen", "-o", exe.relative_to(ROOT),
        )
        subprocess.run([exe, "init"], cwd=root, check=True)
        recovery(exe, directory, preload, env_name)
        assert fresh_random(compiler) == fresh_random(compiler)
        print("Directory recovery, locking and sync passed")


if __name__ == "__main__":
    main()

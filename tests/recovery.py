#!/usr/bin/env python3
"""Exercise rollback and WAL recovery through a launched SQLite program."""

from contextlib import contextmanager
import json
import os
from pathlib import Path
import selectors
import shutil
import signal
import struct
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SCRIPT = ROOT / "tests"
GRANT = "Foreign=hirsel.ai/sqlite@1/sqlite/Sqlite"
MAGIC = bytes.fromhex("d9d505f920a163d7")


def hot_journal(db, super_name=None):
    page_size, = struct.unpack_from("!H", db, 16)
    assert page_size >= 512
    header = MAGIC + struct.pack("!5I", 1, 0, len(db) // page_size, 512, page_size)
    page = db[:page_size]
    checksum = sum(page[page_size - 200:0:-200])
    content = header.ljust(512, b"\0") + struct.pack("!I", 1) + page + struct.pack("!I", checksum)
    if super_name:
        content += (
            struct.pack("!I", 0x40000000 // page_size + 1) + super_name
            + struct.pack("!II", len(super_name), sum(super_name)) + MAGIC
        )
    return content


@contextmanager
def locked(exe, mode):
    with subprocess.Popen([exe, mode], stdin=subprocess.PIPE, stdout=subprocess.PIPE) as child:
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
        subprocess.run([exe, mode], check=True, env=env, timeout=15)

    baseline = db.read_bytes()
    with locked(exe, "holder"):
        run("compete")
    run("read-only")
    assert db.read_bytes() == baseline
    assert list(directory.iterdir()) == [db]

    journal.write_bytes(hot_journal(baseline))
    run("read")
    assert not journal.exists(), "control journal must be recovered"
    refused = hot_journal(baseline, b"/tmp/evil")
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


def fresh_random(compiler, backend):
    output = subprocess.check_output(
        [compiler, "test", ".", "--locked", "--rerun", "--backend", backend, "-j", "2",
         "--grant", GRANT, "--filter", "fl10_random", "--json"], cwd=ROOT, text=True,
    )
    test, = json.loads(output)["tests"]
    assert test["source"] == "executed" and test["stdout"], test
    return test["stdout"]


def main():
    compiler = os.environ.get("HIRSEL", "hirsel")
    cc = shutil.which(os.environ.get("CC", "clang"))
    assert cc, "clang is required for the sync fault injection"
    darwin = sys.platform == "darwin"
    env_name = "DYLD_INSERT_LIBRARIES" if darwin else "LD_PRELOAD"
    fault = SCRIPT / ("sync_fault_darwin.c" if darwin else "sync_fault_linux.c")
    with tempfile.TemporaryDirectory(prefix="sqlite-recovery-") as work:
        root = Path(work)
        preload = root / "sync-fault.so"
        subprocess.run(
            [cc, "-shared", "-fPIC", fault, "-o", preload], check=True
        )
        manifest = (ROOT / "hirsel.hcfg").read_text().replace(
            '("native.hirsel", "native")',
            '("native.hirsel", "native"), ("boundary.hirsel", "boundary")',
        )
        (root / "hirsel.hcfg").write_text(manifest)
        shutil.copyfile(SCRIPT / "boundary.hirsel", root / "boundary.hirsel")
        for pattern in ("*.hirsel", "*.a"):
            for source in ROOT.glob(pattern):
                shutil.copyfile(source, root / source.name)

        for backend in ("cranelift", "llvm"):
            directory = root / backend
            directory.mkdir()
            exe = root / ("sqlite-llvm" if backend == "llvm" else "sqlite-cl")
            subprocess.run(
                [compiler, "run", ".", "--entry", "hirsel.ai/sqlite@1/boundary/main",
                 "--backend", backend, "--cc", cc,
                 "--set", "build.root_limit=67108864",
                 "--grant", GRANT, "--grant", "Stdin", "--grant", "Stdout",
                 "--dir", directory, "-o", exe, "--", "init"],
                cwd=root, check=True,
            )
            recovery(exe, directory, preload, env_name)
            assert fresh_random(compiler, backend) == fresh_random(compiler, backend)
            print(f"{backend}: directory recovery, locking and sync passed")


if __name__ == "__main__":
    main()

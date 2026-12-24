# SPDX-License-Identifier: GPL-2.0-only
# Copyright (c) 2026 Gustavo Amigo
#
# test_backup.py — Functional tests for ByteCaskDB backup hooks.
#
# Tests the BACKUP STAGE START / BACKUP STAGE END protocol, the
# backup_manifest.txt file, the manifest check at startup,
# and end-to-end backup + restore via script and mariabackup.

import os
import shutil
import subprocess
import time
import pytest
import pymysql

from conftest import root_user_args


# ---------------------------------------------------------------------------
# Helpers (session-scoped server tests)
# ---------------------------------------------------------------------------

def _bytecaskdb_dir(mariadb_server):
    return os.path.join(mariadb_server.data_dir, "bytecaskdb")


def _manifest_path(mariadb_server):
    return os.path.join(_bytecaskdb_dir(mariadb_server), "backup_manifest.txt")


def _setup(make_connection, *sqls):
    conn = make_connection()
    with conn.cursor() as cur:
        for sql in sqls:
            cur.execute(sql)
    conn.close()


def _teardown(make_connection, *sqls):
    conn = make_connection()
    with conn.cursor() as cur:
        for sql in sqls:
            try:
                cur.execute(sql)
            except Exception:
                pass
    conn.close()


# ---------------------------------------------------------------------------
# Standalone MariaDB instance for backup/restore tests that need restart
# ---------------------------------------------------------------------------

def _find_bytecask_root():
    d = os.path.dirname(os.path.abspath(__file__))
    while d != os.path.dirname(d):
        if os.path.exists(os.path.join(d, "xmake.lua")) and \
           os.path.exists(os.path.join(d, "bytecaskdb-mariadb-plugin")):
            return d
        d = os.path.dirname(d)
    raise RuntimeError("Cannot find bytecask root")


def _symlink_provider_plugins(plugin_dir):
    for system_dir in ("/usr/lib64/mariadb/plugin", "/usr/lib/mariadb/plugin"):
        if not os.path.isdir(system_dir):
            continue
        for name in os.listdir(system_dir):
            if name.startswith("provider_"):
                src = os.path.join(system_dir, name)
                dst = os.path.join(plugin_dir, name)
                if not os.path.exists(dst):
                    try:
                        os.symlink(src, dst)
                    except OSError:
                        pass
        break


class _StandaloneMariaDB:
    """A self-contained MariaDB instance for backup/restore tests."""

    def __init__(self, root, test_dir, port, skip_grant_tables=True):
        self.root = root
        self.test_dir = test_dir
        self.data_dir = os.path.join(test_dir, "data")
        self.socket_path = os.path.join(test_dir, "mysql.sock")
        self.pid_file = os.path.join(test_dir, "mariadbd.pid")
        self.log_file = os.path.join(test_dir, "error.log")
        self.plugin_dir = os.path.join(root, "bytecaskdb-mariadb-plugin", "build")
        self.port = port
        self.skip_grant_tables = skip_grant_tables
        self._proc = None

    def init_and_start(self):
        os.makedirs(self.data_dir, exist_ok=True)
        os.makedirs(os.path.join(self.test_dir, "tmp"), exist_ok=True)
        subprocess.run(
            ["mariadb-install-db", f"--datadir={self.data_dir}",
             "--auth-root-authentication-method=normal", *root_user_args()],
            check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        )
        _symlink_provider_plugins(self.plugin_dir)
        self._start_daemon()

    def _start_daemon(self):
        cmd = [
            "mariadbd",
            f"--datadir={self.data_dir}",
            f"--socket={self.socket_path}",
            f"--port={self.port}",
            f"--pid-file={self.pid_file}",
            f"--tmpdir={self.test_dir}/tmp",
            f"--plugin-dir={self.plugin_dir}",
            f"--plugin-load-add=bytecaskdb=ha_bytecaskdb.so",
            f"--log-error={self.log_file}",
            *root_user_args(),
        ]
        if self.skip_grant_tables:
            cmd.append("--skip-grant-tables")
        self._proc = subprocess.Popen(
            cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        )
        self._wait_for_connection()

    def kill(self):
        """SIGKILL: a crash. Waits for the process, which holds the DB lock."""
        self._proc.kill()
        self._proc.wait()

    def stop(self):
        if self._proc is None:
            return
        self._proc.terminate()
        try:
            self._proc.wait(30)
        except subprocess.TimeoutExpired:
            self.kill()

    def restart_with_data(self, new_data_dir):
        """Stop, replace data directory, and restart."""
        self.stop()
        if os.path.exists(self.data_dir):
            shutil.rmtree(self.data_dir)
        shutil.copytree(new_data_dir, self.data_dir, symlinks=True)
        self._start_daemon()

    def restart(self):
        """Stop and restart with existing data directory."""
        self.stop()
        self._start_daemon()

    def connect(self):
        return pymysql.connect(
            unix_socket=self.socket_path, user="root", password="",
            autocommit=True, charset="utf8mb4",
        )

    def _wait_for_connection(self, timeout=30):
        for _ in range(timeout):
            time.sleep(1)
            try:
                conn = self.connect()
                conn.close()
                return
            except Exception:
                pass
        raise RuntimeError(
            f"mariadbd did not start within {timeout}s — check {self.log_file}"
        )

    def cleanup(self):
        self.stop()
        shutil.rmtree(self.test_dir, ignore_errors=True)


def _read_manifest(path):
    """Parse backup_manifest.txt, returning (file_lines, through_sequence)."""
    with open(path) as f:
        lines = f.read().splitlines()
    file_lines = [l for l in lines if l and not l.startswith("#")]
    seq = None
    for l in lines:
        if l.startswith("# through_sequence:"):
            seq = int(l.split(":")[1].strip())
    return file_lines, seq


# ---------------------------------------------------------------------------
# Test 1 — BACKUP STAGE START / END completes without error
# ---------------------------------------------------------------------------

def test_backup_stage_succeeds(make_connection):
    """BACKUP STAGE START followed by BACKUP STAGE END completes cleanly."""
    conn = make_connection()
    with conn.cursor() as cur:
        cur.execute("BACKUP STAGE START")
        cur.execute("BACKUP STAGE END")
    conn.close()


# ---------------------------------------------------------------------------
# Test 2 — backup_manifest.txt is written on BACKUP STAGE START
# ---------------------------------------------------------------------------

def test_manifest_file_written(make_connection, mariadb_server):
    """After BACKUP STAGE START, backup_manifest.txt exists with valid content."""
    _setup(
        make_connection,
        "DROP DATABASE IF EXISTS bak_manifest",
        "CREATE DATABASE bak_manifest",
        "CREATE TABLE bak_manifest.t (id INT PRIMARY KEY, v INT) ENGINE=bytecaskdb",
        "INSERT INTO bak_manifest.t VALUES (1, 10), (2, 20), (3, 30)",
    )

    conn = make_connection()
    with conn.cursor() as cur:
        cur.execute("BACKUP STAGE START")

    manifest = _manifest_path(mariadb_server)
    try:
        assert os.path.exists(manifest), "backup_manifest.txt not found"

        file_lines, seq = _read_manifest(manifest)

        assert seq is not None, "Missing through_sequence in manifest"
        assert seq > 0, "through_sequence should be positive"
        assert len(file_lines) > 0, "No files listed in manifest"

        db_dir = _bytecaskdb_dir(mariadb_server)
        for fname in file_lines:
            assert os.path.exists(os.path.join(db_dir, fname)), \
                f"Listed file '{fname}' not found in data directory"

        for fname in file_lines:
            assert fname.endswith(".data") or fname.endswith(".hint"), \
                f"Unexpected file extension: {fname}"
    finally:
        with conn.cursor() as cur:
            cur.execute("BACKUP STAGE END")
        conn.close()
        _teardown(make_connection, "DROP DATABASE IF EXISTS bak_manifest")


# ---------------------------------------------------------------------------
# Test 3 — backup_manifest.txt is removed on BACKUP STAGE END
# ---------------------------------------------------------------------------

def test_manifest_file_removed_on_end(make_connection, mariadb_server):
    """After BACKUP STAGE END, backup_manifest.txt must be gone."""
    conn = make_connection()
    with conn.cursor() as cur:
        cur.execute("BACKUP STAGE START")
        assert os.path.exists(_manifest_path(mariadb_server))
        cur.execute("BACKUP STAGE END")

    assert not os.path.exists(_manifest_path(mariadb_server))
    conn.close()


# ---------------------------------------------------------------------------
# Test 4 — Reads and writes work during backup
# ---------------------------------------------------------------------------

def test_reads_and_writes_during_backup(make_connection):
    """Writes and reads succeed while backup is active (only vacuum is paused)."""
    _setup(
        make_connection,
        "DROP DATABASE IF EXISTS bak_rw",
        "CREATE DATABASE bak_rw",
        "CREATE TABLE bak_rw.t (id INT PRIMARY KEY, v INT) ENGINE=bytecaskdb",
        "INSERT INTO bak_rw.t VALUES (1, 100)",
    )

    backup_conn = make_connection()
    with backup_conn.cursor() as cur:
        cur.execute("BACKUP STAGE START")

    try:
        rw_conn = make_connection()
        with rw_conn.cursor() as cur:
            cur.execute("INSERT INTO bak_rw.t VALUES (2, 200)")

            cur.execute("SELECT id, v FROM bak_rw.t ORDER BY id")
            rows = cur.fetchall()
            assert rows == ((1, 100), (2, 200))
        rw_conn.close()
    finally:
        with backup_conn.cursor() as cur:
            cur.execute("BACKUP STAGE END")
        backup_conn.close()
        _teardown(make_connection, "DROP DATABASE IF EXISTS bak_rw")


# ---------------------------------------------------------------------------
# Test 5 — Data integrity after backup cycle
# ---------------------------------------------------------------------------

def test_data_integrity_after_backup(make_connection):
    """Data inserted before and during backup is intact after BACKUP STAGE END."""
    _setup(
        make_connection,
        "DROP DATABASE IF EXISTS bak_integrity",
        "CREATE DATABASE bak_integrity",
        "CREATE TABLE bak_integrity.t (id INT PRIMARY KEY, v VARCHAR(50)) "
        "ENGINE=bytecaskdb",
    )

    writer = make_connection()
    with writer.cursor() as cur:
        cur.execute("INSERT INTO bak_integrity.t VALUES (1, 'before')")

    backup_conn = make_connection()
    with backup_conn.cursor() as cur:
        cur.execute("BACKUP STAGE START")

    try:
        with writer.cursor() as cur:
            cur.execute("INSERT INTO bak_integrity.t VALUES (2, 'during')")
    finally:
        with backup_conn.cursor() as cur:
            cur.execute("BACKUP STAGE END")
        backup_conn.close()

    with writer.cursor() as cur:
        cur.execute("INSERT INTO bak_integrity.t VALUES (3, 'after')")
        cur.execute("SELECT id, v FROM bak_integrity.t ORDER BY id")
        rows = cur.fetchall()
        assert rows == ((1, "before"), (2, "during"), (3, "after"))
    writer.close()

    _teardown(make_connection, "DROP DATABASE IF EXISTS bak_integrity")


# ---------------------------------------------------------------------------
# Test 6 — Script-based backup + restore
# ---------------------------------------------------------------------------

def test_script_backup_and_restore():
    """Backup via BACKUP STAGE + file copy, restore by replacing data dir."""
    root = _find_bytecask_root()
    test_dir = os.path.join(root, ".mariadb_script_backup_test")
    backup_dir = os.path.join(test_dir, "backup_bytecaskdb")

    server = _StandaloneMariaDB(root, test_dir, port=3310)
    try:
        server.init_and_start()

        # Insert test data.
        conn = server.connect()
        with conn.cursor() as cur:
            cur.execute("CREATE DATABASE bak_script")
            cur.execute(
                "CREATE TABLE bak_script.t "
                "(id INT PRIMARY KEY, v VARCHAR(100)) ENGINE=bytecaskdb"
            )
            for i in range(1, 51):
                cur.execute(
                    "INSERT INTO bak_script.t VALUES (%s, %s)",
                    (i, f"val_{i}"),
                )
        conn.close()

        # BACKUP STAGE START — seals active file, writes manifest.
        backup_conn = server.connect()
        with backup_conn.cursor() as cur:
            cur.execute("BACKUP STAGE START")

        bcdb_dir = os.path.join(server.data_dir, "bytecaskdb")
        manifest_path = os.path.join(bcdb_dir, "backup_manifest.txt")
        assert os.path.exists(manifest_path)

        file_lines, seq = _read_manifest(manifest_path)
        assert seq is not None and seq > 0
        assert len(file_lines) > 0

        # Copy only the files listed in the manifest + the manifest itself.
        os.makedirs(backup_dir, exist_ok=True)
        for fname in file_lines:
            shutil.copy2(os.path.join(bcdb_dir, fname), backup_dir)
        shutil.copy2(manifest_path, backup_dir)

        with backup_conn.cursor() as cur:
            cur.execute("BACKUP STAGE END")
        backup_conn.close()

        # Verify manifest removed from live server.
        assert not os.path.exists(manifest_path)

        # --- Restore ---
        # Stop server, replace bytecaskdb/ with backup copy, restart.
        server.stop()
        shutil.rmtree(bcdb_dir)
        shutil.copytree(backup_dir, bcdb_dir)
        server._start_daemon()

        # Manifest should be consumed on startup.
        assert not os.path.exists(
            os.path.join(bcdb_dir, "backup_manifest.txt")
        ), "backup_manifest.txt should be removed after restore"

        # Verify all 50 rows.
        conn = server.connect()
        with conn.cursor() as cur:
            cur.execute("SELECT COUNT(*) FROM bak_script.t")
            assert cur.fetchone()[0] == 50

            cur.execute("SELECT id, v FROM bak_script.t ORDER BY id")
            rows = cur.fetchall()
            for i, (rid, rv) in enumerate(rows, start=1):
                assert rid == i and rv == f"val_{i}", \
                    f"Row mismatch at {i}: got ({rid}, {rv})"

        # Engine operational after restore.
        with conn.cursor() as cur:
            cur.execute("INSERT INTO bak_script.t VALUES (51, 'restored')")
            cur.execute("SELECT v FROM bak_script.t WHERE id = 51")
            assert cur.fetchone()[0] == "restored"
        conn.close()

    finally:
        server.cleanup()


# ---------------------------------------------------------------------------
# Test 7 — A manifest that does not match the directory stops the engine
# ---------------------------------------------------------------------------

_ENGINE_MISSING = 1286  # ER_UNKNOWN_STORAGE_ENGINE


def _query(server, sql):
    conn = server.connect()
    try:
        with conn.cursor() as cur:
            cur.execute(sql)
            return cur.fetchall()
    finally:
        conn.close()


def _assert_refused(server, *logged):
    with pytest.raises(pymysql.err.MySQLError) as e:
        _query(server, "SELECT id FROM bak.t")
    assert e.value.args[0] == _ENGINE_MISSING
    with open(server.log_file, errors="replace") as f:
        log = f.read()
    for text in logged:
        assert text in log


def _files(db_dir):
    return {n: os.path.getsize(os.path.join(db_dir, n)) for n in os.listdir(db_dir)
            if n.endswith((".data", ".hint"))}


@pytest.fixture
def server_with_row():
    """A server whose table bak.t holds row 1, torn down after the test."""
    root = _find_bytecask_root()
    server = _StandaloneMariaDB(
        root, os.path.join(root, ".mariadb_manifest_test"), port=3311)
    try:
        server.init_and_start()
        for sql in ("CREATE DATABASE bak",
                    "CREATE TABLE bak.t (id INT PRIMARY KEY) ENGINE=bytecaskdb",
                    "INSERT INTO bak.t VALUES (1)"):
            _query(server, sql)
        yield server
    finally:
        server.cleanup()


def test_crash_during_backup_loses_nothing(server_with_row):
    """A server killed during a backup refuses its data until the manifest is
    deleted, then opens it with the writes made since the backup began."""
    server = server_with_row
    db_dir = os.path.join(server.data_dir, "bytecaskdb")
    manifest = os.path.join(db_dir, "backup_manifest.txt")
    backup_conn = server.connect()
    with backup_conn.cursor() as cur:
        cur.execute("BACKUP STAGE START")
    _query(server, "INSERT INTO bak.t VALUES (2)")
    server.kill()
    before = _files(db_dir)

    server._start_daemon()
    _assert_refused(server, "is not listed in backup_manifest.txt",
                    "refusing to open")
    assert _files(db_dir) == before
    assert not os.path.exists(os.path.join(db_dir, "discarded"))

    server.stop()
    os.remove(manifest)
    server._start_daemon()
    assert _query(server, "SELECT id FROM bak.t ORDER BY id") == ((1,), (2,))


@pytest.mark.parametrize("damage", ["empty", "cut", "file missing", "unreadable"])
def test_bad_manifest_is_refused(server_with_row, damage):
    """Taken as it stands, each of these would open with files left out."""
    server = server_with_row
    db_dir = os.path.join(server.data_dir, "bytecaskdb")
    manifest = os.path.join(db_dir, "backup_manifest.txt")
    server.stop()
    names = sorted(_files(db_dir))
    if damage == "unreadable":
        os.mkdir(manifest)
    else:
        listed = {"empty": [], "cut": names[:-1],
                  "file missing": names + ["data_x.data"]}[damage]
        with open(manifest, "w") as f:
            f.writelines(n + "\n" for n in listed)
    before = _files(db_dir)

    server._start_daemon()
    _assert_refused(server, "backup_manifest.txt")
    assert _files(db_dir) == before


def test_backup_start_fails_when_the_manifest_cannot_be_written(server_with_row):
    server = server_with_row
    manifest = os.path.join(server.data_dir, "bytecaskdb", "backup_manifest.txt")
    os.makedirs(os.path.join(manifest, "x"))
    conn = server.connect()
    with conn.cursor() as cur:
        with pytest.raises(pymysql.err.MySQLError, match="backup failed"):
            cur.execute("BACKUP STAGE START")
        # The session stays in the stage until END. Ending it here rather than
        # by closing the connection waits for the plugin to be done.
        cur.execute("BACKUP STAGE END")
        shutil.rmtree(manifest)
        cur.execute("BACKUP STAGE START")
        assert os.path.getsize(manifest) > 0
        cur.execute("BACKUP STAGE END")
    conn.close()


# ---------------------------------------------------------------------------
# Test 8 — mariabackup + manual bytecaskdb copy (real operator workflow)
# ---------------------------------------------------------------------------

@pytest.mark.skipif(
    not shutil.which("mariabackup"),
    reason="mariabackup not installed",
)
def test_mariabackup_backup_and_restore():
    """mariabackup for .frm/binlog + BACKUP STAGE copy for bytecaskdb data.

    mariabackup does not copy engine-specific data directories for unknown
    engines. The operator must copy bytecaskdb/ separately. This test
    simulates the real workflow:
      1. mariabackup --backup (captures .frm, InnoDB, Aria, binlog position)
      2. BACKUP STAGE START on a separate connection (seals + writes manifest)
      3. Copy bytecaskdb/ files listed in manifest into the backup
      4. BACKUP STAGE END
      5. mariabackup --prepare
      6. Restore: replace data dir with backup, restart
    """
    root = _find_bytecask_root()
    test_dir = os.path.join(root, ".mariadb_mariabackup_test")
    backup_dir = os.path.join(test_dir, "backup")

    server = _StandaloneMariaDB(root, test_dir, port=3312, skip_grant_tables=False)
    try:
        server.init_and_start()

        # Insert test data.
        conn = server.connect()
        with conn.cursor() as cur:
            cur.execute("CREATE DATABASE bak_mdb")
            cur.execute(
                "CREATE TABLE bak_mdb.t "
                "(id INT PRIMARY KEY, v VARCHAR(100)) ENGINE=bytecaskdb"
            )
            for i in range(1, 101):
                cur.execute(
                    "INSERT INTO bak_mdb.t VALUES (%s, %s)",
                    (i, f"value_{i}"),
                )
        conn.close()

        # Step 1: mariabackup --backup (captures .frm files, InnoDB, Aria).
        os.makedirs(backup_dir, exist_ok=True)
        result = subprocess.run(
            ["mariabackup", "--backup",
             f"--target-dir={backup_dir}",
             f"--socket={server.socket_path}",
             "--user=root"],
            capture_output=True, text=True,
        )
        assert result.returncode == 0, \
            f"mariabackup --backup failed:\n{result.stderr}"

        # Step 2: BACKUP STAGE START — seal + manifest.
        backup_conn = server.connect()
        with backup_conn.cursor() as cur:
            cur.execute("BACKUP STAGE START")

        # Step 3: Copy bytecaskdb files listed in manifest.
        bcdb_dir = os.path.join(server.data_dir, "bytecaskdb")
        manifest_path = os.path.join(bcdb_dir, "backup_manifest.txt")
        assert os.path.exists(manifest_path)

        file_lines, seq = _read_manifest(manifest_path)
        assert len(file_lines) > 0

        backup_bcdb = os.path.join(backup_dir, "bytecaskdb")
        os.makedirs(backup_bcdb, exist_ok=True)
        for fname in file_lines:
            shutil.copy2(os.path.join(bcdb_dir, fname), backup_bcdb)
        shutil.copy2(manifest_path, backup_bcdb)

        # Step 4: BACKUP STAGE END.
        with backup_conn.cursor() as cur:
            cur.execute("BACKUP STAGE END")
        backup_conn.close()

        # Step 5: mariabackup --prepare.
        result = subprocess.run(
            ["mariabackup", "--prepare",
             f"--target-dir={backup_dir}"],
            capture_output=True, text=True,
        )
        assert result.returncode == 0, \
            f"mariabackup --prepare failed:\n{result.stderr}"

        # Step 6: Restore — replace data dir with backup, restart.
        server.restart_with_data(backup_dir)

        # Manifest consumed on startup.
        restored_bcdb = os.path.join(server.data_dir, "bytecaskdb")
        assert not os.path.exists(
            os.path.join(restored_bcdb, "backup_manifest.txt")
        ), "backup_manifest.txt should be removed after restore"

        # Verify all 100 rows.
        conn = server.connect()
        with conn.cursor() as cur:
            cur.execute("SELECT COUNT(*) FROM bak_mdb.t")
            count = cur.fetchone()[0]
            assert count == 100, f"Expected 100 rows, got {count}"

            cur.execute("SELECT id, v FROM bak_mdb.t ORDER BY id")
            rows = cur.fetchall()
            for i, (rid, rv) in enumerate(rows, start=1):
                assert rid == i, f"Row {i}: expected id={i}, got {rid}"
                assert rv == f"value_{i}", \
                    f"Row {i}: expected value_{i}, got {rv}"

        # Engine operational after restore.
        with conn.cursor() as cur:
            cur.execute(
                "INSERT INTO bak_mdb.t VALUES (101, 'post_restore')"
            )
            cur.execute("SELECT v FROM bak_mdb.t WHERE id = 101")
            assert cur.fetchone()[0] == "post_restore"
        conn.close()

    finally:
        server.cleanup()

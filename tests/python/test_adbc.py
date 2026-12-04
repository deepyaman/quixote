"""The bundled ADBC driver through adbc_driver_manager's DB-API layer."""
import pyarrow as pa
import pytest

adbc_dbapi = pytest.importorskip("adbc_driver_manager.dbapi")
import quixote.adbc as qadbc  # noqa: E402


@pytest.fixture
def conn():
    with qadbc.connect(db_kwargs={"quixote.cpu_threads": "2"}) as c:
        yield c


def test_driver_exports_only_adbc_entry_points():
    import ctypes

    library = ctypes.CDLL(str(qadbc.driver_path()))
    assert hasattr(library, "AdbcDriverInit") and hasattr(library, "QuixoteAdbcDriverInit")
    # Driver-manager names must not be exported, or loading beside a manager could interpose them.
    assert not hasattr(library, "AdbcDatabaseNew") and not hasattr(library, "AdbcStatementExecuteQuery")


def test_query_returns_arrow(conn):
    with conn.cursor() as cur:
        cur.execute("SELECT x, x * 2 AS y FROM (VALUES (1), (2)) t(x) ORDER BY x")
        assert cur.fetch_arrow_table().to_pydict() == {"x": [1, 2], "y": [2, 4]}


def test_parameters_and_ddl(conn):
    with conn.cursor() as cur:
        cur.execute("CREATE TABLE base AS SELECT x FROM (VALUES (1), (2), (3)) t(x)")
        cur.execute("SELECT sum(x) AS s FROM base WHERE x >= ?", (2,))
        assert cur.fetchall() == [(5,)]


def test_ingest_and_metadata(conn):
    data = pa.table({"k": [1, 2, 3], "name": ["a", "b", "c"]})
    with conn.cursor() as cur:
        assert cur.adbc_ingest("people", data, mode="create") == 3
        cur.execute("SELECT name FROM people WHERE k > 1 ORDER BY k")
        assert cur.fetchall() == [("b",), ("c",)]
    assert conn.adbc_get_table_schema("people") == data.schema
    objects = conn.adbc_get_objects(depth="tables").read_all().to_pylist()
    tables = [t["table_name"] for c in objects for s in c["catalog_db_schemas"] for t in (s["db_schema_tables"] or [])]
    assert "people" in tables
    info = conn.adbc_get_info()
    assert info["vendor_name"] == "Quixote"


def test_errors_map_to_dbapi(conn):
    with conn.cursor() as cur:
        with pytest.raises(adbc_dbapi.ProgrammingError):
            cur.execute("SELECT * FROM missing")
        with pytest.raises(adbc_dbapi.NotSupportedError):
            cur.execute("WITH RECURSIVE r AS (SELECT 1) SELECT * FROM r")


def test_connections_share_the_database():
    import adbc_driver_manager

    with adbc_driver_manager.AdbcDatabase(driver=str(qadbc.driver_path()), entrypoint="AdbcDriverInit") as db:
        with adbc_driver_manager.AdbcConnection(db) as first, adbc_driver_manager.AdbcConnection(db) as second:
            with adbc_driver_manager.AdbcStatement(first) as stmt:
                stmt.set_sql_query("CREATE TABLE shared AS SELECT 7 AS v")
                stmt.execute_update()
            with adbc_driver_manager.AdbcStatement(second) as stmt:
                stmt.set_sql_query("SELECT v FROM shared")
                handle, _ = stmt.execute_query()
                assert pa.RecordBatchReader._import_from_c(handle.address).read_all().to_pydict() == {"v": [7]}


def test_installed_manifest_loads_by_name_and_uri(tmp_path, monkeypatch):
    import tomllib

    path = qadbc.install_manifest(tmp_path)
    assert path == tmp_path / "quixote.toml"
    manifest = tomllib.loads(path.read_text())
    assert manifest["Driver"]["shared"] == str(qadbc.driver_path())
    assert manifest["Driver"]["entrypoint"] == "AdbcDriverInit"
    # ADBC driver managers (and tools such as databow) find quixote.toml by name.
    monkeypatch.setenv("ADBC_DRIVER_PATH", str(tmp_path))
    for kwargs in [dict(driver="quixote"), dict(uri="quixote://")]:
        with adbc_dbapi.connect(autocommit=True, **kwargs) as conn, conn.cursor() as cur:
            cur.execute("SELECT 42 AS answer")
            assert cur.fetchall() == [(42,)]


def test_statements_without_rows_report_a_count(conn):
    with conn.cursor() as cur:
        cur.execute("CREATE TABLE t AS SELECT x FROM (VALUES (1), (2)) v(x)")
        assert cur.fetch_arrow_table().to_pydict() == {"Count": [2]}
        assert cur.rowcount == 2


def test_module_cli_prints_paths(capsys, tmp_path):
    assert qadbc._main(["path"]) == 0
    assert capsys.readouterr().out.strip() == str(qadbc.driver_path())
    assert qadbc._main(["install", "--dir", str(tmp_path)]) == 0
    assert (tmp_path / "quixote.toml").is_file()

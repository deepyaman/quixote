"""ADBC 1.1 driver for Quixote.

The driver is a standalone shared library bundled in this package; it links no
Python, Arrow or Parquet libraries. Load it with any ADBC driver manager:

    import quixote.adbc
    with quixote.adbc.connect() as conn, conn.cursor() as cur:
        cur.execute("SELECT 42 AS answer")
        print(cur.fetchall())

`connect()` needs the optional `adbc-driver-manager` package, and Arrow-returning
cursor methods such as `fetch_arrow_table()` also need PyArrow. Quixote runs in
autocommit mode only.
"""
from __future__ import annotations

from collections.abc import Mapping
import pathlib
import sys

__all__ = ["driver_path", "connect"]


def driver_path() -> pathlib.Path:
    """Return the path of the bundled libquixote_adbc shared library."""
    from . import _native

    name = "libquixote_adbc.dylib" if sys.platform == "darwin" else "libquixote_adbc.so"
    # The driver is installed beside the compiled extension (also for editable installs).
    path = pathlib.Path(_native.__file__).with_name(name)
    if not path.is_file():
        raise FileNotFoundError(f"the Quixote ADBC driver is not installed: {path}")
    return path


def connect(*, db_kwargs: Mapping[str, str] | None = None, conn_kwargs: Mapping[str, str] | None = None):
    """Open a DB-API 2.0 connection to a new in-memory Quixote database.

    db_kwargs accepts quixote.cpu_threads, quixote.io_threads, quixote.memory_limit
    and quixote.query_memory_limit (byte counts and thread counts as strings).
    """
    from adbc_driver_manager import dbapi

    return dbapi.connect(driver=str(driver_path()), entrypoint="AdbcDriverInit",
                         db_kwargs=dict(db_kwargs or {}), conn_kwargs=dict(conn_kwargs or {}), autocommit=True)

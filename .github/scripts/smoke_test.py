"""Loads a built clj_query extension into the duckdb Python client and runs one query in the clojure dialect."""
import sys

import duckdb

con = duckdb.connect(config={"allow_unsigned_extensions": "true"})
con.execute(f"LOAD '{sys.argv[1]}'")
con.execute("SET current_dialect = 'clojure'")
rows = con.execute("(-> (from (range 5) :as r [n]) (where (> n 2)) (select [sq (* n n)]))").fetchall()
assert rows == [(9,), (16,)], rows
version = con.execute("SELECT extension_version FROM duckdb_extensions() WHERE extension_name = 'clj_query'").fetchone()[0]
print(f"clj_query {version} loads and runs on DuckDB {duckdb.__version__}")

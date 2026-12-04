"""Loads a built clj_query extension into the duckdb Python client and runs one query in the clojure dialect."""
import sys

import duckdb

con = duckdb.connect(config={"allow_unsigned_extensions": "true"})
con.execute(f"LOAD '{sys.argv[1]}'")
con.execute("SET current_dialect = 'clojure'")
rows = con.execute("(-> (from (range 5) :as r [n]) (where (> n 2)) (select [sq (* n n)]))").fetchall()
assert rows == [(9,), (16,)], rows
print("clj_query loads and runs on", duckdb.__version__)

"""Installs clj_query from a signed extension repository directory with signature checks on, and runs one query."""
import sys
import tempfile

import duckdb

repo_dir = sys.argv[1]
home = tempfile.mkdtemp()
con = duckdb.connect(config={
    "extension_directories": [f"{home}/extensions"],
    "extension_repository_directory": f"{home}/repositories",
})
con.execute("SET allow_extension_repositories = 'allowed'")
con.execute(f"CREATE EXTENSION REPOSITORY clj_test WITH PREFIX '{repo_dir}'")
con.execute("INSTALL clj_query FROM clj_test")
con.execute("LOAD clj_query FROM clj_test")
con.execute("SET current_dialect = 'clojure'")
rows = con.execute("(-> (from (range 5) :as r [n]) (where (> n 2)) (select [sq (* n n)]))").fetchall()
assert rows == [(9,), (16,)], rows
print("clj_query installs from the signed repository and loads with signature checks on")

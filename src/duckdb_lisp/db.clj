(ns duckdb-lisp.db
  "Runs emitted queries on DuckDB over JDBC, and loads the native `clj_query` extension."
  (:require [clojure.java.io :as io]
            [duckdb-lisp.core :as core]
            [next.jdbc :as jdbc]
            [next.jdbc.result-set :as rs]))

(def extension-path "build/release/extension/clj_query/clj_query.duckdb_extension")

(defn connect
  "Opens an in-memory DuckDB connection; with `{:native? true}` it also loads the `clojure` dialect."
  ([] (connect {}))
  ([{:keys [native?]}]
   (let [conn (jdbc/get-connection {:jdbcUrl "jdbc:duckdb:"
                                     :allow_unsigned_extensions "true"})]
     (when native?
       (jdbc/execute! conn [(str "LOAD '" (.getAbsolutePath (io/file extension-path)) "'")]))
     conn)))

(defn execute!
  "Runs a SQL string, or the SQL emitted for an AST, returning rows as unqualified maps."
  [conn q]
  (jdbc/execute! conn [(if (string? q) q (core/sql q))] {:builder-fn rs/as-unqualified-maps}))

(defn explain
  "Returns DuckDB's physical plan for `q`."
  [conn q]
  (->> (execute! conn (str "EXPLAIN " (if (string? q) q (core/sql q))))
       (map :explain_value)
       (apply str)))

(defn load-module!
  "Creates the views and macros defined in the `.cljq` module at `path`."
  [conn path]
  (doseq [stmt (core/module-sql path)]
    (jdbc/execute! conn [stmt])))

(defn execute-native!
  "Runs `.cljq` source text through the native `clojure` dialect of the connection."
  [conn source]
  (jdbc/execute! conn ["SET current_dialect = 'clojure'"])
  (try
    (jdbc/execute! conn [source] {:builder-fn rs/as-unqualified-maps})
    (finally
      (jdbc/execute! conn ["RESET current_dialect"]))))

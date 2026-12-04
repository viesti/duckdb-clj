(ns duckdb-lisp.core
  "Public API: reads query forms, composes them with host-defined stages and queries, and emits SQL."
  (:require [clojure.java.io :as io]
            [clojure.string :as str]
            [duckdb-lisp.ast :as ast]
            [duckdb-lisp.emit :as emit]
            [duckdb-lisp.macro :as macro]
            [duckdb-lisp.normalize :as normalize]
            [duckdb-lisp.reader :as reader])
  (:import (java.io PushbackReader)))

;; The function constructors of the architecture guide, re-exported for threading with `->`.
(def scan ast/scan)
(def filter-rel ast/filter-rel)
(def project ast/project)
(def join-rel ast/join-rel)
(def aggregate ast/aggregate)
(def order-by ast/order-by)
(def limit ast/limit)

(defn- stage-resolver
  "Finds stages defined with `defstage` through the aliases and refers of namespace `ns-sym`."
  [ns-sym]
  (fn [sym]
    (when-let [v (and (symbol? sym) (find-ns ns-sym) (ns-resolve (find-ns ns-sym) sym))]
      (when (::stage (meta v)) @v))))

(defonce ^{:doc "Macros defined with `defmacro` forms, by name."} macros (atom {}))

(defn define-macro!
  "Records the macro of a `(defmacro name [params] body)` form for later queries."
  [form]
  (let [[name m] (macro/definition form)]
    (swap! macros assoc name m)
    name))

(defn read-query
  "Reads a relation form into an AST, expanding macros, substituting `env` symbols and resolving stages from `ns-sym`."
  ([form] (read-query form {} (ns-name *ns*)))
  ([form env ns-sym]
   (binding [reader/*env* env
             reader/*resolve-stage* (stage-resolver ns-sym)]
     (ast/validate! (reader/read-relation (macro/expand @macros form))))))

(defmacro q
  "Reads the query form `form` without evaluating it; locals in scope are substituted as parameters."
  [form]
  (let [locals (into {} (map (fn [s] [(list 'quote s) s])) (keys &env))]
    `(read-query '~form ~locals '~(ns-name *ns*))))

(defmacro defquery
  "Defines a function of `params` returning the AST of `form`, where params appear as literals or relations."
  [name params form]
  `(defn ~name ~params
     (read-query '~form ~(into {} (map (fn [p] [(list 'quote p) p])) params) '~(ns-name *ns*))))

(defmacro defstage
  "Defines a pipeline stage usable inside `->` forms as `(name args...)`; `stages` run in order on the input."
  [name params & stages]
  `(def ~(vary-meta name assoc ::stage true)
     (fn [source# & args#]
       (let [env# (zipmap '~params args#)]
         (binding [reader/*env* env#
                   reader/*resolve-stage* (#'stage-resolver '~(ns-name *ns*))]
           (reduce #'reader/read-stage source# '~stages))))))

(defn sql
  "Emits SQL for an AST, after algebraic normalization unless `{:normalize? false}`."
  ([node] (sql node {}))
  ([node {:keys [normalize?] :or {normalize? true}}]
   (emit/emit (cond-> node normalize? normalize/normalize))))

(defn sql-naive
  "Emits one nested SELECT per AST node, as the reference emitter of the architecture guide does."
  [node]
  (emit/emit-naive node))

(def emit-ast sql)

;; ---------------------------------------------------------------------------
;; Statements and modules

(defn- create-sql [{:keys [kind name query params table? body]}]
  (case kind
    :view (str "CREATE OR REPLACE VIEW " (emit/ident name) " AS " (sql query))
    :macro (str "CREATE OR REPLACE MACRO " (emit/ident name)
                "(" (str/join ", " (map emit/ident params)) ") AS "
                (if table? (str "TABLE " (sql body)) (emit/expr body)))))

(defn statement-sql
  "Emits SQL for a top-level form: a query, `(def ...)`, `(defn ...)` or `(explain ...)`. A `(defmacro ...)` form
  is recorded for later forms and returns nil."
  [form]
  (if (and (seq? form) (= 'defmacro (first form)))
    (do (define-macro! form) nil)
    (let [{:keys [kind query] :as stmt} (reader/read-statement (macro/expand @macros form))]
      (case kind
        :query (sql (ast/validate! query))
        :explain (str "EXPLAIN " (sql (ast/validate! query)))
        (create-sql stmt)))))

(defn read-forms
  "Reads every form of a `.cljq` source string; a `;` after a form is a comment to the Clojure reader."
  [source]
  (with-open [r (PushbackReader. (io/reader (.getBytes ^String source)))]
    (binding [*read-eval* false]
      (loop [forms []]
        (let [form (read {:eof ::eof} r)]
          (if (= ::eof form) forms (recur (conj forms form))))))))

(defn module-sql
  "Emits one SQL statement per form of a `.cljq` module (a file path or resource)."
  [path]
  (let [file (io/file path)
        source (slurp (if (.exists file) file (io/resource path)))]
    (into [] (keep statement-sql) (read-forms source))))

# **Architecture Guide & Development Roadmap: Clojure Query Language for DuckDB**

> Status: implemented. The native extension (phase 3) is the project; the Clojure host compiler (phases 1 and 2) was written first and removed once the extension had its own tests. Later additions are described in the README. Originally named "DuckDB Clojure Query Language - Architecture Guide & Roadmap.md".

# **Executive Summary**

This document outlines the design and implementation roadmap for bringing a Clojure/Lisp-style query dialect to DuckDB. It explores both host-level compilation (S-expressions compiling to relational algebra and optimized SQL) and a native DuckDB extension utilizing DuckDB's pluggable parser architecture (PEG parser).

# **1\. Core Architectural Strategy**

## **1.1 The Dialect Concept**

Instead of merely writing SQL strings inside Clojure, the query language models relational operations as composable S-expressions. Queries are represented as pure data (AST) and transformed via pure functions into DuckDB logical query representations.

Key features:

* **Prefix relational operators**: `(scan ...)`, `(filter ...)`, `(project ...)`, `(join ...)`, `(aggregate ...)`.  
* **Lexical scoping / CTE bindings**: `(let [...])` constructs that compile directly into Common Table Expressions (WITH clauses) or subquery scopes.  
* **Composable pipelines**: Using threading macros (`->`) or higher-order functions to assemble reusable transformation chains.

## **1.2 Comparison of Implementation Approaches**

| Feature | Host-Level S-Expression Compiler | Native DuckDB Extension (PEG Parser) |
| :---- | :---- | :---- |
| **Host Dependency** | Requires Clojure / JVM or ClojureScript runtime | Standalone DuckDB binary / extension library (`.duckdb_extension`) |
| **Portability** | Produces SQL strings or JDBC/Arrow calls | Works inside DuckDB CLI, Python, Node.js, R, etc. |
| **Development Speed** | Immediate REPL feedback, rapid iteration | Slower C++ compilation, ABI compatibility testing |
| **Composability** | Full host Clojure language features (macros, specs) | Scoped strictly to parser grammar and C++ AST hooks |
| **Verification & Debug** | Validates against EXPLAIN / EXPLAIN ANALYZE | Intercepts tokens directly into DuckDB `LogicalOperator` nodes |

# **2\. AST Specification & Relational Algebra Mapping**

The AST represents standard relational algebra nodes as structured maps:

* **Scan**: `{:op :scan, :table :customers, :alias :c}`  
* **Filter**: `{:op :filter, :source <source-node>, :predicate [:= :status "active"]}`  
* **Project**: `{:op :project, :source <source-node>, :exprs [:id :name :email]}`  
* **Join**: `{:op :join, :type :inner, :left <source-node>, :right <source-node>, :on [:= :c.id :o.customer_id]}`  
* **Aggregate**: `{:op :aggregate, :source <source-node>, :by [:region], :aggs {:total-sales [:sum :amount]}}`  
* **Scope / Let**: `{:op :let, :bindings [[:active-users <source-node>]], :body <target-node>}`

# **3\. Reference Clojure Implementation**

## **3.1 Core Operator Constructors & Pipeline Helpers**

```
(ns duckdb-lisp.core
  (:require [clojure.string :as str]))

(defn scan [table & [{:keys [as]}]]
  {:op :scan
   :table table
   :alias as})

(defn filter-rel [source pred]
  {:op :filter
   :source source
   :pred pred})

(defn project [source exprs]
  {:op :project
   :source source
   :exprs exprs})

(defn join-rel [left right on & [{:keys [type] :or {type :inner}}]]
  {:op :join
   :type type
   :left left
   :right right
   :on on})

(defn aggregate [source by aggs]
  {:op :aggregate
   :source source
   :by by
   :aggs aggs})
```

## **3.2 SQL Emission Engine**

```
(defmulti emit-ast :op)

(defn emit-expr \[expr\]  
(cond  
(vector? expr)  
(let \[\[op & args\] expr\]  
(case op  
:= (str (emit-expr (first args)) " \= " (emit-expr (second args)))  
:\> (str (emit-expr (first args)) " \> " (emit-expr (second args)))  
:\< (str (emit-expr (first args)) " \< " (emit-expr (second args)))  
:and (str "(" (str/join " AND " (map emit-expr args)) ")")  
:or (str "(" (str/join " OR " (map emit-expr args)) ")")  
:sum (str "SUM(" (emit-expr (first args)) ")")  
:count (str "COUNT(" (emit-expr (first args)) ")")  
:avg (str "AVG(" (emit-expr (first args)) ")")  
(str (name op) "(" (str/join ", " (map emit-expr args)) ")")))  
(keyword? expr) (name expr)  
(string? expr) (str "'" expr "'")  
:else (str expr)))

(defmethod emit-ast :scan \[{:keys \[table alias\]}\]  
(str "SELECT \* FROM " (name table) (when alias (str " AS " (name alias)))))

(defmethod emit-ast :filter \[{:keys \[source pred\]}\]  
(str "SELECT \* FROM (" (emit-ast source) ") AS \_sub WHERE " (emit-expr pred)))

(defmethod emit-ast :project \[{:keys \[source exprs\]}\]  
(let \[projected (if (map? exprs)  
(map (fn \[\[alias expr\]\] (str (emit-expr expr) " AS " (name alias))) exprs)  
(map emit-expr exprs))\]  
(str "SELECT " (str/join ", " projected) " FROM (" (emit-ast source) ") AS \_sub")))

(defmethod emit-ast :aggregate \[{:keys \[source by aggs\]}\]  
(let \[by-strs (map emit-expr by)  
agg-strs (map (fn \[\[alias expr\]\] (str (emit-expr expr) " AS " (name alias))) aggs)  
select-list (concat by-strs agg-strs)\]  
(str "SELECT " (str/join ", " select-list)  
" FROM (" (emit-ast source) ") AS \_sub"  
(when (seq by-strs) (str " GROUP BY " (str/join ", " by-strs))))))

```

### 3.3 Example Query Construction

```clojure
;; Expressing an analytical pipeline with Clojure threading:
(defn top-spending-regions [min-order-amount]
  (-> (scan :orders {:as :o})
      (filter-rel [:> :amount min-order-amount])
      (aggregate [:region] {:total-sales [:sum :amount]
                            :order-count [:count :id]})
      (filter-rel [:> :total-sales 10000])
      emit-ast))
````

# **4\. Phase-by-Phase Development Roadmap**

## **Phase 1: Host AST Prototype (Clojure / REPL)**

* Validate algebraic completeness against core DuckDB SQL expressions.  
* Implement AST normalization and algebraic simplification (e.g., predicate pushdown, projection merging).  
* Verify generated queries against `EXPLAIN` in DuckDB to ensure optimal plan generation.

## **Phase 2: Lexical Scoping & Module System**

* Support `let`\-style scope bindings (`WITH` / Common Table Expressions).  
* Build reusable transformation libraries that can be imported and composed across query files.  
* Add Malli schema validation for query AST structures.

## **Phase 3: Native DuckDB Extension Architecture (PEG Parser)**

* Set up the DuckDB C++ extension template (`duckdb/extension-template`).  
* Register custom grammar hooks into DuckDB's parser pipeline.  
* Implement tokenization for S-expressions (parentheses, symbols, keywords, literals).  
* Construct DuckDB's internal `ParsedExpression` and `QueryNode` tree directly in C++, bypassing text SQL generation.  
* Package as an installable/loadable DuckDB extension (`LOAD 'clojure_query';`).

# **5\. Antigravity & Agent Coding Setup Guide**

For iterative development in Antigravity or AI-assisted agent environments:

* **Core Sandbox**: Initialize with `deps.edn` featuring `org.duckdb/duckdb_jdbc` and `next.jdbc`.  
* **Test Harness**: Set up in-memory DuckDB test suites comparing raw SQL results with emitted Clojure queries.  
* **C++ Bridge**: Maintain clear separation between the relational AST layer and the DuckDB extension boundary.


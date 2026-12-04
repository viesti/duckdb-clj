# duckdb-clj: a Clojure-style query language for DuckDB

[DuckDB](https://duckdb.org/) version 2.0 uses a [PEG](https://en.wikipedia.org/wiki/Parsing_expression_grammar) parser for SQL, and DuckDB allows extending the parser with a custom extension, so one could have a dialect for querying with quite different syntax, but still use DuckDB's functionality. Hearing PEG reminded me of the use of PEG in [Cursive, the Clojure plugin for IntelliJ](https://cursive-ide.com/), which Colin Fleming describes in his [Clojure Conj 2015 talk](https://www.youtube.com/watch?v=kt4haSH2xcs&t=1048s). So, this provided me the rationale to try if we could have a Lispy way to ask things from a duckling 🦆

An experiment that follows the plan in the architecture guide ([docs/01-architecture-guide.md](docs/01-architecture-guide.md)). One S-expression query language has two implementations:

- A Clojure host compiler (phases 1 and 2) reads query forms into relational-algebra maps, normalizes them and emits SQL that runs over JDBC.
- A native DuckDB extension, `clj_query` (phase 3), registers a `clojure` dialect with DuckDB 2.0's runtime-extensible PEG parser. Inside DuckDB the same text is parsed straight into `SelectNode` and `ParsedExpression` trees, with no SQL text in between.

The tests run every query through both implementations and compare the results.

```clojure
(def customers
  (from [[1 "Ada" "eu"] [2 "Bob" "us"] [3 "Cy" "apac"]] :as c [id name region]));

(def orders
  (from [[10 1 120 "active"] [11 1 80 "active"] [12 2 300 "cancelled"]
         [13 2 950 "active"] [14 3 40 "active"] [15 3 15000 "active"]]
        :as o [id customer-id amount status]));

(def active-orders
  (-> (from orders) (where (= status "active"))));

(defn big-spenders [rel min-amount]          ;; a stage: a table macro over its input relation
  (-> (from rel) (where (>= amount min-amount))));

(defn orders-by-region [min-amount]          ;; a parametrised query built from the parts above
  (-> (from active-orders :as o)
      (join (from customers :as c) (= o.customer-id c.id))
      (big-spenders min-amount)
      (aggregate [region] [total-sales (sum amount) order-count (count)])
      (order-by (desc total-sales))));

(from (orders-by-region 100));
```

## Installing the extension

CI builds the extension for linux_amd64, linux_arm64 and osx_arm64 and publishes the builds as a DuckDB extension repository at https://kimmo.tiuhti.net/duckdb-clj. That page also has a walkthrough and snippets for Python and next.jdbc. The builds load into DuckDB v2.0.1 only. The repository is signed: add it once per machine, and DuckDB stores its signing key and accepts only extensions signed with that key from it.

```sql
SET allow_extension_repositories = 'allowed';
CREATE EXTENSION REPOSITORY IF NOT EXISTS duckdb_clj WITH PREFIX 'https://kimmo.tiuhti.net/duckdb-clj';
INSTALL clj_query FROM duckdb_clj;
```

Then, in every session:

```sql
LOAD clj_query FROM duckdb_clj;
SET current_dialect = 'clojure';
(-> (from (range 5) :as r [n]) (where (> n 2)));
RESET current_dialect;  -- back to SQL
```

To try it on data, write rows inline and name their columns. `def` stores the query as a view:

```clojure
(def orders
  (from [[1 "eu" 120] [2 "us" 80] [3 "eu" 300] [4 "apac" 950]] :as o [id region amount]));
(-> (from orders) (aggregate [region] [total (sum amount) n (count)]) (order-by (desc total)));
```

SQL still works while the dialect is active. Any statement that does not start with `(` is read as SQL, so the two can be mixed:

```sql
SELECT region, count(*) AS n FROM orders GROUP BY region;
```

`INSTALL` keeps an extension that is already installed. After a new build is published, run `FORCE INSTALL clj_query FROM duckdb_clj;` to replace it. Each build carries a version derived from git, for example `v0.1.0-g84f74f0` (see [docs/03-releases.md](docs/03-releases.md)), and `SELECT extension_version FROM duckdb_extensions() WHERE extension_name = 'clj_query'` shows which build is installed. The signing key's fingerprint is on the repository page, and `SELECT key_fingerprints FROM duckdb_extension_repositories() WHERE repository_name = 'duckdb_clj'` shows the key DuckDB stored. `SELECT installed_from FROM duckdb_extensions() WHERE extension_name = 'clj_query'` shows where the installed copy came from.

Each workflow run also keeps the builds as artifacts named `clj_query-<platform>`.

## Running it

```bash
make configure build   # clones DuckDB v2.0.1 into vendor/ and builds the shell and the extension (~15 min the first time)
make test              # Clojure unit tests plus the host/native cross-checks
make shell             # DuckDB shell with the clojure dialect selected
make repo              # lays out build/repo as an extension repository for this platform
```

The built shell has the extension linked in. The loadable build is at build/release/extension/clj_query/clj_query.duckdb_extension. It loads into any DuckDB v2.0.1 that allows unsigned extensions, including the `org.duckdb/duckdb_jdbc 2.0.1.0` driver (see `duckdb-lisp.db/connect`):

```sql
LOAD 'build/release/extension/clj_query/clj_query.duckdb_extension';
SET current_dialect = 'clojure';
(-> (from orders) (where (> amount 100)) (select id region));
RESET current_dialect;
```

## The language

| Form | Meaning |
| --- | --- |
| `(from t)`, `(from t :as a)`, `(from t :as a [col ...])` | Reads a table, view, CTE, file (`(from "x.parquet")`) or table function (`(from (range 10))`). A column list renames the first columns in order. |
| `(from [[1 "a"] [2 "b"]] :as t [id name])` | Reads inline rows (SQL's `VALUES`). Without a column list the columns are `col0`, `col1`, .... |
| `(-> rel stage...)` | Threads a relation through stages. |
| `(where p)` | Filters rows. |
| `(select e... [name e ...])` | Projects. A binding vector, as in `let`, names its expressions in order. |
| `(aggregate [keys...] [name agg ...])` | Groups by the keys and computes the named aggregates. |
| `(window [keys...] [order...] [name f ...])` | Adds window functions computed over partitions of `keys` sorted by `order`, keeping every row. A `where` after it filters on the results. |
| `(order-by e (desc e) (asc e))`, `(limit n [offset])`, `(distinct)` | Sorts, slices and deduplicates. |
| `(join rel on)`, `left-join`, `right-join`, `full-join`, `(cross-join rel)` | Joins the threaded relation with `rel`. |
| `(let [name rel ...] body)` | Binds common table expressions. |
| `(f args...)` as a stage | Calls the table macro `f` with the threaded relation as its first argument. |
| `(def name rel)` | Creates or replaces a view. |
| `(defn name [params] rel-or-expr)` | Creates a table macro or a scalar macro. |
| `(defmacro name [params] form)` | Defines a syntax macro: later forms are rewritten with the template before they are read. |
| `(explain rel)` | Shows DuckDB's plan. |

Vectors and maps in expressions build DuckDB lists and structs: `[1 2 3]` and `{:name "Ada" :tags ["a" "b"]}`. Fields are read Clojure's way, and the same forms work on structs, maps and JSON:

| Form | Meaning |
| --- | --- |
| `(:city address)` | Reads one field (`address['city']`). |
| `(get x k)`, `(get x k default)` | Reads a key or a list position. The default applies when the value is NULL, so it suits maps and JSON (a struct field that does not exist is a bind error). |
| `(get-in x [:user :address :city])` | Follows a path. Positions count from 0, as in Clojure. |
| `(-> x :user :address :city)`, `(->> x (f a))` | Threads a value through fields and calls inside an expression, as in Clojure. |
| `(from-json doc {:plan :string :seats :int :tags [:string]})` | Converts JSON into a typed struct, so fields come back as `VARCHAR`, `INTEGER` and so on instead of JSON. |

Lists take Clojure's sequence functions. Their function argument is `#(...)` (with `%`, `%1`, `%2`), `(fn [x] ...)`, a keyword such as `:name`, or a function name such as `upper` or `+`:

| Form | Meaning |
| --- | --- |
| `(map f xs)` | `list_transform`, as in `(map :name members)`. |
| `(filter f xs)`, `(remove f xs)` | `list_filter`, keeping or dropping the elements `f` is true for. |
| `(reduce f xs)`, `(reduce f init xs)` | `list_reduce`, as in `(reduce + amounts)`. |
| `(zipmap ks vs)` | Builds a DuckDB `MAP` from a list of keys and a list of values. |

`->>` threads a list through them: `(->> members (filter #(= (:role %) "admin")) (map :name))`. Inside `#(...)`, `%` names the parameter rather than modulo; use `mod` there. `#(...)` literals cannot be nested, as in Clojure.

Keyword keys follow the same kebab-to-snake rule as column names (`:total-sales` reads `total_sales`), and string keys are used as written (`(get doc "user-id")`).

Expressions are prefix calls. `=`, `not=`, `<`, `>`, `<=` and `>=` chain like Clojure's. The language also has `and`, `or`, `not`, `nil?`, `some?`, `(in x [...])` (a set `#{...}` works too, and `(#{"eu" "us"} region)` tests membership as in Clojure), arithmetic, `like`, `ilike`, `if`, `cond` (with `:else`), `str`, `(count)` and `count-distinct`. Any other head becomes a DuckDB function call. Names are kebab-case: `total-sales`, `:total-sales` and `o.customer-id` refer to `total_sales` and `o.customer_id`. A single `;` ends a statement, `;;` starts a comment, and `#_` drops the form after it, so `#_(where ...)` switches off one stage of a pipeline. Clojure reads a lone `;` as a comment, so the same `.cljq` file also loads on the host.

## Layout

| Path | Contents |
| --- | --- |
| `src/duckdb_lisp/ast.clj` | AST constructors from the guide (`scan`, `filter-rel`, `project`, ...) and the Malli schema. |
| `src/duckdb_lisp/reader.clj` | Reads query forms into the AST. |
| `src/duckdb_lisp/normalize.clj` | Filter fusion, predicate pushdown through projections, aggregates and joins, and projection merging. |
| `src/duckdb_lisp/emit.clj` | The guide's naive emitter (one SELECT per node) and a flattening emitter. |
| `src/duckdb_lisp/core.clj` | `q`, `defquery`, `defstage`, `sql` and module loading. |
| `src/duckdb_lisp/macro.clj` | `defmacro` expansion. |
| `src/duckdb_lisp/db.clj` | JDBC execution, `explain`, and loading the native extension. |
| `extension/clj_query/src/clj_tokenizer.cpp` | Tokenizer: reads each Clojure statement through the reader, expands macros and emits tokens; hands SQL statements to DuckDB's tokenizer. |
| `extension/clj_query/src/clj_reader.cpp` | Reads forms (brackets, strings, numbers and symbols such as `order-by` and `->`) and expands `defmacro` templates. |
| `extension/clj_query/src/clj_query_extension.cpp` | Registers the dialect: the grammar rules, a terminal matcher and the transform hook. |
| `extension/clj_query/src/clj_transformer.cpp` | Turns the parse tree into DuckDB AST nodes. Each stage is a module that supplies its own grammar rules and transform. |
| `examples/` | Fixture tables and the `sales.cljq` module. |
| `docs/` | Long-form specifications, numbered in the order they were written. |

## Composition

Queries compose at four levels.

1. In the database. `def` and `defn` store views and macros in the catalog. A user-defined stage is a table macro whose first parameter is a relation: `(from rel)` inside the macro compiles to `query_table(rel)`, and threading into the stage binds the upstream pipeline as a CTE and passes the CTE's name. These parts work from SQL, from the host, and from any later `clojure`-dialect statement.
2. On the host. `defstage` and `defquery` define Clojure functions that build the AST. They resolve through ordinary namespaces and aliases, for example `(-> (from orders) (sales/active) (sales/region-totals))` in test/duckdb_lisp/core_test.clj, and a query value can be read with `(from base)`.
3. As syntax. `defmacro` rewrites forms before they are read, so a macro can take column names, stages or whole pipelines, which a DuckDB macro cannot. Used as a stage, the stages before it become its first argument, as with Clojure's `->`. Natively, the tokenizer reads each statement into a form tree, expands it and then emits tokens; the macros belong to the database instance. On the host, `core/macros` holds them.
4. In the grammar. Every built-in stage (`where`, `select`, `join`, ...) is registered as a `CljStageModule` with its own PEG rules, and the dialect adds each one as an alternative of `CljStage`. A new stage needs only one more registration, with no change to the core grammar or transformer.

## Findings

- DuckDB 2.0.1 runs on the PEG parser by default, and `DialectExtension` lets a loadable extension replace the tokenizer, add rules, override terminal matchers and attach transforms. A whole new surface syntax fits in about 1,100 lines of C++. The `clojure` dialect prepends `CljStatement` to `Statement`, so the SQL grammar stays available while the dialect is active. The two languages tokenize differently (Clojure treats commas as whitespace and reads `order-by` as one symbol), so the dialect's tokenizer hands each statement that does not start with `(` to DuckDB's own SQL tokenizer. SQL and Clojure statements can then be mixed in one script.
- The PEG transformer works on named rule results. One generic walker collects the named `Clj*` children of each rule, which keeps the transform code independent of how the matcher nests choices, options and repeats.
- The naive and flattened SQL for the same pipeline produce identical physical plans (`normalization-preserves-plans`): DuckDB's optimizer already pushes filters into scans and joins. Host-side normalization therefore mostly improves readability of the emitted SQL. The flattening emitter is still needed for correctness, because nesting one SELECT per node loses the second alias of a join, so a later stage cannot refer to `c.name`.
- On DuckDB 2.0, passing a bare identifier as a table-function argument is deprecated, so a stage receives its CTE name as a string.
- `range(5) AS r` renames the single output column of `range` to `r`, so `r.range` does not resolve. Table-function aliases need care.

## Limits

- No `UNION`, `CAST` or DML yet. Window frames other than DuckDB's default cannot be written yet.
- The DuckDB shell skips a line that starts with `#` at the start of a statement before the parser sees it, so a statement that opens with `#_` must be indented there. `duckdb -c`, JDBC and the Python client are not affected, and neither is `#_` inside a form.
- A field read from JSON is still JSON (`"pro"` with quotes), so it does not compare with a plain string. Convert with `from-json` first. Positions in JSON arrays count from 0 in DuckDB, so an integer key on raw JSON is one off; `from-json` turns JSON arrays into lists, where integer keys count correctly.
- On the host, maps with more than 8 keys do not keep their order, so struct literals with more fields can get a different field order there than in the native dialect.
- Natively, macros live in the database instance's memory, not in the database file, so a module that defines them has to be loaded again after a restart. A macro is recorded when its form is read, so the DuckDB shell can record a complete `defmacro` while highlighting it, before Enter. Macros are not hygienic: a template's symbols are used as written.
- A SQL statement that starts with `(`, such as `(SELECT 1) UNION (SELECT 2)`, is read as a Clojure form while the dialect is active.
- When a built-in stage is malformed, for example `(where)`, the error names the stage rather than the exact missing argument.
- Autocomplete in the shell does not suggest dialect forms, because the terminal matcher reports no suggestions.

## Examples

The examples use the `customers` and `orders` tables from the example at the top, which examples/fixtures.sql also creates. In `make shell`, run `.read examples/fixtures.sql` first.

### Filtering and computing columns

Comparisons chain as in Clojure, so `(< 50 amount 1000)` tests a range. A binding vector in `select` names computed columns:

```clojure
(-> (from orders)
    (where (and (= status "active") (< 50 amount 1000)))
    (select id [with-vat (* amount 1.24)
                size     (cond (> amount 500) "large" (> amount 100) "medium" :else "small")
                label    (str "order-" id)]));
```

### Membership and patterns

A set called as a function tests membership. `in` takes a vector or a set, and `like` and `ilike` match patterns:

```clojure
(-> (from customers) (where (#{"eu" "us"} region)) (select name region));
(-> (from customers) (where (in region ["eu" "apac"])) (select name));
(-> (from customers) (where (ilike name "a%")) (select name));
```

### Sorting, slicing and distinct rows

`limit` takes an optional offset, so this skips the largest order and returns the next three:

```clojure
(-> (from orders) (order-by (desc amount) id) (limit 3 1) (select id amount));
(-> (from orders) (select status) (distinct) (order-by status));
```

### Aggregating

```clojure
(-> (from orders)
    (aggregate [status] [n (count) customers (count-distinct customer-id) biggest (max amount)])
    (order-by status));
```

With no keys, `aggregate` produces one row over the whole input: `(-> (from orders) (aggregate [] [total (sum amount)]))`.

### Joins

`join`, `left-join`, `right-join` and `full-join` take a relation and a condition. Each side keeps its alias, so later stages can read `c.name` and `o.id`:

```clojure
(-> (from customers :as c)
    (left-join (from orders :as o) (and (= o.customer-id c.id) (> o.amount 500)))
    (select c.name [big-order o.id])
    (order-by c.name));
```

### Comparing rows with a total

An aggregate without keys produces one row, which `cross-join` attaches to every reading:

```clojure
(let [readings (from "examples/readings.csv" :as r [sensor at celsius])
      overall  (-> (from readings) (aggregate [] [mean (avg celsius)]))]
  (-> (from readings)
      (cross-join (from overall))
      (where (> celsius mean))
      (select sensor at celsius)));
```

### Naming intermediate results with `let`

Each binding in `let` becomes a common table expression. A later binding and the body can read earlier ones with `from`.

```clojure
(let [eu        (-> (from customers) (where (= region "eu")))
      eu-orders (-> (from orders :as o)
                    (join (from eu :as e) (= o.customer-id e.id)))]
  (-> (from eu-orders)
      (aggregate [name] [total (sum amount)])));
```

### Views, functions and stages

`def` stores a view. `defn` stores a DuckDB macro: a scalar function when the body is an expression, and a table macro when it is a query. A table macro whose first parameter is a relation can be used as a stage:

```clojure
(def active-orders (-> (from orders) (where (= status "active"))));
(defn with-vat [x] (* x 1.24));
(defn status-is [rel s] (-> (from rel) (where (= status s))));

(-> (from orders) (status-is "cancelled") (select id [gross (with-vat amount)]));
```

All three live in the database, so SQL can use them too: `SELECT id, with_vat(amount) FROM status_is('orders', 'cancelled');`.

### Naming the columns of a source

examples/readings.csv has no header row, so DuckDB names its columns `column0`, `column1` and `column2`. A column list after `:as` gives them names:

```clojure
(-> (from "examples/readings.csv" :as r [sensor at celsius])
    (aggregate [sensor] [low (min celsius) high (max celsius)])
    (order-by sensor));
```

The same works for table functions, whose output columns are often named after the function: `(from (generate-series 1 3) :as g [n])`.

### Inline data

A vector of row vectors is a source of its own, like SQL's `VALUES`. Here a small lookup table is joined with `orders`:

```clojure
(-> (from [[10 "gold"] [12 "silver"]] :as t [order-id tier])
    (join (from orders :as o) (= t.order-id o.id))
    (select o.id tier o.amount));
```

### Nested data

Vectors build lists and maps build structs. Keywords read fields, `get-in` follows a path, and `get` takes a default for missing keys:

```clojure
(-> (from customers)
    (select name [profile {:region region :tags ["customer" region]}])
    (select name [region     (:region profile)
                  second-tag (get-in profile [:tags 1])
                  tier       (get (zipmap ["Ada"] ["gold"]) name "standard")]));
```

`->` threads a value through fields and functions inside an expression, so `(-> doc :user :name upper)` reads `upper(doc['user']['name'])`.

### JSON

`from-json` describes the shape of a JSON document as EDN and gives back a typed struct. Keyword accessors then read typed fields:

```clojure
(def events
  (from [[1 (json-object "type" "signup" "user" (json-object "email" "ada@x.io" "plan" "pro"))]
         [2 (json-object "type" "upgrade" "user" (json-object "email" "bob@x.io" "plan" "team"))]]
        :as e [id payload]));

(-> (from events)
    (select id [event (from-json payload {:type :string :user {:email :string :plan :string}})])
    (where (#{"pro" "team"} (-> event :user :plan)))
    (select id [kind (:type event) email (get-in event [:user :email])]));
```

### Functions over lists

```clojure
(def teams
  (from [[1 [{:name "Ada" :role "admin"} {:name "Bob" :role "dev"} {:name "Cy" :role "admin"}] [3 4 5]]]
        :as t [id members amounts]));

(-> (from teams)
    (select id [admins (->> members (filter #(= (:role %) "admin")) (map :name))
                devs   (->> members (remove #(= (:role %) "admin")) (map :name))
                total  (reduce + amounts)
                squares (reduce (fn [acc x] (+ acc (* x x))) 0 amounts)]));
```

### Window functions

`window` partitions and sorts once for all its functions. The known window and aggregate functions inside an expression get the window too, so `(- amount (lag amount))` is the change from the previous row. With an order, aggregates such as `sum` are running totals; with an empty order `[]` they cover the whole partition.

```clojure
;; the two largest orders per region, with a running total and the change from the previous order
(-> (from orders :as o)
    (join (from customers :as c) (= o.customer-id c.id))
    (window [region] [(desc amount)]
            [rank (rank) running (sum amount) delta (- amount (lag amount))])
    (where (<= rank 2))
    (select region id amount rank running delta));
```

### Syntax macros

A DuckDB macro receives values and relations. A syntax macro receives the forms themselves, so a column name or an ordering can be a parameter:

```clojure
(defmacro top-n [rel col n]
  (-> (from rel) (order-by (desc col)) (limit n)));

(defmacro latest-per [rel key ts]
  (-> (from rel)
      (window [key] [(desc ts)] [rn (row-number)])
      (where (= rn 1))));

(defmacro between? [x lo hi] (and (>= x lo) (<= x hi)));

(-> (from orders) (where (between? amount 50 500)) (top-n amount 2));
(-> (from orders) (latest-per customer-id amount) (select customer-id id amount));
```

### Switching off a stage

`#_` drops the form after it, so a stage can be switched off without deleting it. `;;` starts a comment:

```clojure
(-> (from orders)
    (where (= status "active"))
    #_(where (> amount 1000))   ;; not applied
    (aggregate [] [n (count)]));
```

### Mixing SQL and Clojure

While the dialect is active, a statement that does not start with `(` is read as SQL. A view defined in one language can be read from the other:

```clojure
(def big-orders (-> (from orders) (where (> amount 500))));
SELECT id, amount FROM big_orders ORDER BY id;
```

### Query plans

`explain` shows the plan DuckDB chose. Here the filter has been pushed into the table scan:

```clojure
(explain (-> (from orders) (where (> amount 100))));
```

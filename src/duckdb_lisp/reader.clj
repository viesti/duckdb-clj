(ns duckdb-lisp.reader
  "Reads the S-expression query language (the same text the native `clojure` dialect parses) into AST maps."
  (:require [clojure.string :as str]
            [duckdb-lisp.ast :as ast]))

(defn column
  "Turns a symbol or keyword such as `o.customer-id` or `:o/customer-id` into the column keyword `:o.customer_id`."
  [x]
  (let [s (if (keyword? x)
            (cond->> (name x) (namespace x) (str (namespace x) "."))
            (str/replace (str x) "/" "."))]
    (keyword (str/replace s "-" "_"))))

(defn- head [form]
  (when (seq? form) (first form)))

;; `env` maps symbols to host values (query parameters, or AST nodes to read from) and
;; `resolve-stage` finds host-defined stages; both come from `defquery` / `defstage`.
(def ^:dynamic *env* {})
(def ^:dynamic *resolve-stage* (constantly nil))
;; Parameters of the table macro being read; `(from param)` reads the relation passed in.
(def ^:dynamic *table-params* #{})

(defn read-expr [form]
  (cond
    (and (symbol? form) (contains? *env* form)) (*env* form)
    (= 'nil form) nil
    (#{'true 'false} form) (= 'true form)
    (= '* form) :*
    (= :else form) :else
    (or (symbol? form) (keyword? form)) (column form)
    (or (string? form) (number? form) (boolean? form) (nil? form)) form
    (vector? form) (into [:tuple] (map read-expr form))
    ;; sets are unordered; sorting keeps the emitted IN list stable
    (set? form) (into [:tuple] (map read-expr (sort-by pr-str form)))
    (and (seq? form) (set? (first form)))
    (do (when-not (= 2 (count form))
          (throw (ex-info "A set tests membership of one value: (#{...} x)" {:form form})))
        [:in (read-expr (second form)) (read-expr (first form))])
    (seq? form) (let [[op & args] form]
                  (into [(keyword (str op))] (map read-expr args)))
    :else (throw (ex-info (str "Cannot read expression: " (pr-str form)) {:form form}))))

(defn- read-bindings
  "Reads a `[name expr ...]` binding vector into named projection items, keeping source order."
  [form]
  (when-not (and (vector? form) (even? (count form)))
    (throw (ex-info (str "Expected a binding vector [name expr ...]: " (pr-str form)) {:form form})))
  (mapv (fn [[n e]] (ast/item (read-expr e) (column n))) (partition 2 form)))

(defn- read-items
  "Reads `(select ...)` arguments: expressions, and binding vectors that name their expressions."
  [forms]
  (vec (mapcat (fn [form]
                 (cond
                   (vector? form) (read-bindings form)
                   (map? form) (throw (ex-info (str "Name select items with a binding vector [name expr ...], "
                                                    "not a map: " (pr-str form))
                                               {:form form}))
                   :else [(ast/item (read-expr form))]))
               forms)))

(declare read-relation)

(defn- relation-form? [form]
  (contains? '#{from -> let} (head form)))

(defn- read-source [form alias]
  (cond
    (and (symbol? form) (map? (*env* form)))
    (cond-> (*env* form) alias (ast/rename alias))

    (contains? *table-params* form)
    (ast/table-fn :query_table [(column form)] alias)

    (relation-form? form)
    (cond-> (read-relation form) alias (ast/rename alias))

    (vector? form)
    (do (when-not (every? vector? form)
          (throw (ex-info "Inline rows are a vector of row vectors: (from [[1 \"a\"] [2 \"b\"]])" {:form form})))
        (ast/values-rel (map #(map read-expr %) form) alias))

    (seq? form)
    (ast/table-fn (column (first form)) (map read-expr (rest form)) alias)

    (string? form) (ast/scan form alias)
    :else (ast/scan (column form) alias)))

(defn- read-stage [source form]
  (let [[op & args] (if (seq? form) form [form])]
    (case op
      where (ast/filter-rel source (read-expr (first args)))
      select (ast/project source (read-items args))
      aggregate (let [[by aggs] args]
                  {:op :aggregate :source source :by (mapv read-expr by)
                   :aggs (if aggs (read-bindings aggs) [])})
      order-by (ast/order-by source (map (fn [k]
                                           (if (#{'desc 'asc} (head k))
                                             [(read-expr (second k)) (keyword (str (first k)))]
                                             (read-expr k)))
                                         args))
      limit (apply ast/limit source (map read-expr args))
      distinct (ast/distinct-rel source)
      (join left-join right-join full-join cross-join)
      (ast/join-rel source (read-relation (first args)) (some-> (second args) read-expr)
                    {:type ({'join :inner 'left-join :left 'right-join :right
                             'full-join :full 'cross-join :cross} op)})
      (if-let [stage (*resolve-stage* op)]
        (apply stage source args)
        (ast/apply-stage source (column op) (map read-expr args))))))

(defn read-relation [form]
  (case (head form)
    from (let [[_ source as alias columns & more] form]
           (when-not (and (or (nil? as) (and (= :as as) (symbol? alias)))
                          (or (nil? columns) (vector? columns))
                          (empty? more))
             (throw (ex-info "Expected (from source), (from source :as a) or (from source :as a [col ...])"
                             {:form form})))
           (-> (read-source source (some-> alias column))
               (ast/with-columns (map column columns))))
    -> (reduce read-stage (read-relation (second form)) (drop 2 form))
    let (let [[_ bindings body] form]
          (ast/let-rel (for [[n rel] (partition 2 bindings)]
                         [(column n) (read-relation rel)])
                       (read-relation body)))
    (throw (ex-info (str "Expected a relation (from / -> / let): " (pr-str form)) {:form form}))))

(defn read-statement
  "Reads a top-level form into `{:kind :query|:view|:macro ...}`."
  [form]
  (case (head form)
    def (let [[_ n rel] form]
          {:kind :view :name (column n) :query (read-relation rel)})
    defn (let [[_ n params body] form
               table? (relation-form? body)]
           {:kind :macro :name (column n) :params (mapv column params) :table? table?
            :body (binding [*table-params* (set params)]
                    (if table? (read-relation body) (read-expr body)))})
    explain {:kind :explain :query (read-relation (second form))}
    {:kind :query :query (read-relation form)}))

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

(declare read-expr read-tuple)

(defn- field-name
  "Names a struct field or JSON key: keywords follow the kebab-to-snake rule of columns, strings stay as written."
  [k]
  (cond (keyword? k) (str/replace (name k) "-" "_")
        (string? k) k
        :else (throw (ex-info (str "Map keys must be keywords or strings, found " (pr-str k)) {:key k}))))

(defn- read-key [k]
  (cond (keyword? k) (field-name k)
        ;; Clojure counts positions from 0 and DuckDB lists from 1
        (int? k) (inc k)
        :else (read-expr k)))

(defn- thread [[op x & steps]]
  (reduce (fn [acc step]
            (cond (not (seq? step)) (list step acc)
                  (= '-> op) (apply list (first step) acc (rest step))
                  :else (apply list (concat step [acc]))))
          x steps))

(def ^:private json-types
  {:int "INTEGER" :integer "INTEGER" :long "BIGINT" :bigint "BIGINT" :double "DOUBLE" :float "DOUBLE"
   :string "VARCHAR" :varchar "VARCHAR" :text "VARCHAR" :bool "BOOLEAN" :boolean "BOOLEAN"
   :date "DATE" :timestamp "TIMESTAMP" :json "JSON"})

(defn- json-shape
  "Renders a from-json shape such as `{:a :int :tags [:varchar]}` as the JSON structure DuckDB's from_json takes."
  [shape]
  (cond (keyword? shape) (str "\"" (get json-types shape (str/upper-case (name shape))) "\"")
        (vector? shape) (str "[" (json-shape (first shape)) "]")
        (map? shape) (str "{" (str/join "," (for [[k v] shape] (str "\"" (field-name k) "\":" (json-shape v)))) "}")
        :else (throw (ex-info (str "A from-json shape is a type keyword, a vector or a map, found " (pr-str shape))
                              {:shape shape}))))

(defn- lambda
  "Reads a lambda whose parameters, given as symbols, are bound to `names` in its body."
  [params names body]
  (binding [*env* (merge *env* (zipmap params names))]
    [:lambda (vec names) (read-expr body)]))

(defn- read-fn-literal [[op params body & more]]
  (when (or (not (vector? params)) (seq more))
    (throw (ex-info "Expected (fn [params] body)" {:form (list* op params body more)})))
  (if (= 'fn* op)
    ;; Clojure's reader turns #(...) into fn* with gensym parameters
    (lambda params (map #(keyword (str "__p" %)) (range 1 (inc (max 1 (count params))))) body)
    (do (when (empty? params)
          (throw (ex-info "A DuckDB lambda needs at least one parameter" {:params params})))
        (lambda params (map column params) body))))

(defn- read-fn
  "Reads the function argument of `map`, `filter` or `reduce` as a lambda taking `arity` parameters."
  [f arity]
  (let [params (map #(symbol (str "__p" %)) (range 1 (inc arity)))]
    (cond (keyword? f) (lambda params [:__p1] (list f (first params)))
          (symbol? f) (lambda params (map keyword params) (apply list f params))
          (and (seq? f) ('#{fn fn*} (first f))) (read-fn-literal f)
          :else (throw (ex-info "Expected a function: #(...), (fn [x] ...), a keyword or a function name"
                                {:form f})))))

(defn read-expr [form]
  (cond
    (and (symbol? form) (contains? *env* form)) (*env* form)
    (= 'nil form) nil
    (#{'true 'false} form) (= 'true form)
    (= '* form) :*
    (= :else form) :else
    (or (symbol? form) (keyword? form)) (column form)
    (or (string? form) (number? form) (boolean? form) (nil? form)) form
    (vector? form) (into [:list] (map read-expr form))
    (map? form) (into [:struct] (mapcat (fn [[k v]] [(field-name k) (read-expr v)]) form))
    (set? form) (throw (ex-info "A set #{...} is only allowed as a membership test: (#{...} x) or (in x #{...})"
                                {:form form}))
    (and (seq? form) (set? (first form)))
    (do (when-not (= 2 (count form))
          (throw (ex-info "A set tests membership of one value: (#{...} x)" {:form form})))
        [:in (read-expr (second form)) (read-tuple (first form))])
    (and (seq? form) ('#{in not-in} (first form)))
    (let [[op x coll] form] [(keyword (name op)) (read-expr x) (read-tuple coll)])
    (and (seq? form) ('#{-> ->>} (first form))) (read-expr (thread form))
    (and (seq? form) (keyword? (first form)))
    (let [[k x & more] form]
      (when (or (nil? x) (seq more))
        (throw (ex-info (str "(" k " x) reads one field of one value") {:form form})))
      [:get (read-expr x) (read-key k)])
    (and (seq? form) ('#{get get-in} (first form)))
    (let [[op x k default] form
          value (if (= 'get op)
                  [:get (read-expr x) (read-key k)]
                  (reduce (fn [acc k] [:get acc (read-key k)]) (read-expr x) k))]
      (if (= 4 (count form)) [:coalesce value (read-expr default)] value))
    (and (seq? form) ('#{fn fn*} (first form))) (read-fn-literal form)
    (and (seq? form) ('#{map filter remove} (first form)))
    (let [[op f xs & more] form
          [_ names body :as fn] (read-fn f 1)]
      (when (or (nil? xs) (seq more))
        (throw (ex-info (str "Expected (" op " f xs) over one list") {:form form})))
      [(if (= 'map op) :list_transform :list_filter) (read-expr xs)
       (if (= 'remove op) [:lambda names [:not body]] fn)])
    (and (seq? form) (= 'reduce (first form)))
    (let [[_ f a b] form]
      (if (= 4 (count form))
        [:list_reduce (read-expr b) (read-fn f 2) (read-expr a)]
        [:list_reduce (read-expr a) (read-fn f 2)]))
    (and (seq? form) (= 'zipmap (first form))) (into [:map] (map read-expr (rest form)))
    (and (seq? form) (= 'from-json (first form)))
    [:from_json (read-expr (second form)) (json-shape (nth form 2))]
    (seq? form) (let [[op & args] form]
                  (into [(keyword (str op))] (map read-expr args)))
    :else (throw (ex-info (str "Cannot read expression: " (pr-str form)) {:form form}))))

(defn- read-tuple
  "Reads the list of `in`: a vector, or a set sorted so the emitted SQL is stable."
  [coll]
  (into [:tuple] (map read-expr (if (set? coll) (sort-by pr-str coll) coll))))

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

(def ^:private window-fns
  #{"row_number" "rank" "dense_rank" "percent_rank" "cume_dist" "ntile" "lag" "lead" "first_value" "last_value"
    "nth_value" "sum" "avg" "mean" "min" "max" "count" "count_distinct" "median" "mode" "stddev" "variance"
    "string_agg" "list" "arg_min" "arg_max" "any_value" "first" "last" "bool_and" "bool_or" "product"})

(def ^:private operators
  #{:= :not= :< :> :<= :>= :and :or :not :nil? :some? :in :not-in :+ :- :* :/ :% :mod :like :ilike :if :cond
    :tuple :list :struct :get :lambda :coalesce})

(defn- window-fn? [e]
  (and (vector? e) (contains? window-fns (str/replace (name (first e)) "-" "_"))))

(defn- contains-window-fn? [e]
  (and (vector? e) (some #(or (window-fn? %) (contains-window-fn? %)) (rest e))))

(defn- windowed
  "Gives the window to the known window and aggregate functions in `e`. A top-level call to any other
  function gets the window only when nothing inside it does."
  [e partition order top?]
  (cond (and (vector? e) (not (operators (first e)))
             (or (window-fn? e) (and top? (not (contains-window-fn? e)))))
        [:over e partition order]
        (vector? e) (into [(first e)] (map #(windowed % partition order false)) (rest e))
        :else e))

(defn- read-order-key [k]
  (if (#{'desc 'asc} (head k))
    [(read-expr (second k)) (keyword (str (first k)))]
    (read-expr k)))

(defn- read-stage [source form]
  (let [[op & args] (if (seq? form) form [form])]
    (case op
      where (ast/filter-rel source (read-expr (first args)))
      select (ast/project source (read-items args))
      aggregate (let [[by aggs] args]
                  {:op :aggregate :source source :by (mapv read-expr by)
                   :aggs (if aggs (read-bindings aggs) [])})
      order-by (ast/order-by source (map read-order-key args))
      window (let [[partition order items] args
                   partition (into [:tuple] (map read-expr partition))
                   order (into [:tuple] (for [k order
                                              :let [k (read-order-key k)]]
                                          (if (and (vector? k) (#{:asc :desc} (second k)) (= 2 (count k)))
                                            [(second k) (first k)]
                                            k)))]
               {:op :window :source source
                :items (mapv (fn [{e :expr :as it}] (assoc it :expr (windowed e partition order true)))
                             (read-bindings items))})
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

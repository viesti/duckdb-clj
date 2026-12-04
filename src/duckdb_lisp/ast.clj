(ns duckdb-lisp.ast
  "Relational algebra nodes as plain maps, their constructors and a Malli schema."
  (:require [malli.core :as m]
            [malli.error :as me]))

;; Expressions are data too: a keyword is a column (`:o.amount`), a string, number,
;; boolean or nil is a literal, and `[op & args]` is an operator or function call.

(defn scan
  "Reads a table, view, CTE or file."
  ([table] (scan table nil))
  ([table alias] {:op :scan :table table :alias alias}))

(defn table-fn
  "Reads from a table function or table macro call."
  ([f args] (table-fn f args nil))
  ([f args alias] {:op :table-fn :fn f :args (vec args) :alias alias}))

(defn values-rel
  "Reads inline rows, each a vector of expressions of the same length."
  ([rows] (values-rel rows nil))
  ([rows alias]
   (let [widths (set (map count rows))]
     (when (or (empty? rows) (< 1 (count widths)))
       (throw (ex-info "Inline rows must be a non-empty vector of rows with the same number of values"
                       {:rows rows}))))
   {:op :values :rows (mapv vec rows) :alias alias}))

(defn rename
  "Names a relation so its columns can be qualified with `alias`."
  [source alias]
  {:op :rename :source source :alias alias})

(defn with-columns
  "Renames the first columns of a `scan`, `table-fn`, `values` or `rename` node in order, like SQL's `AS t(a, b)`."
  [node columns]
  (cond-> node (seq columns) (assoc :columns (vec columns))))

(defn filter-rel [source pred]
  {:op :filter :source source :pred pred})

(defn item
  "Builds a projection item from an expression and an optional output name."
  ([expr] {:expr expr})
  ([expr as] (cond-> {:expr expr} as (assoc :as as))))

(defn- items [exprs]
  (if (map? exprs)
    (mapv (fn [[as expr]] (item expr as)) exprs)
    (mapv #(if (and (map? %) (contains? % :expr)) % (item %)) exprs)))

(defn project
  "Selects `exprs`, either a sequence of expressions or a map of output name to expression."
  [source exprs]
  {:op :project :source source :items (items exprs)})

(defn join-rel
  ([left right on] (join-rel left right on {}))
  ([left right on {:keys [type] :or {type :inner}}]
   {:op :join :type type :left left :right right :on on}))

(defn aggregate
  "Groups `source` by the `by` expressions and computes the `aggs` map of name to aggregate."
  [source by aggs]
  {:op :aggregate :source source :by (vec by) :aggs (items aggs)})

(defn order-by
  "Sorts by `keys`, each an expression or `[expr :desc]`."
  [source keys]
  {:op :order :source source
   :keys (mapv (fn [k] (if (and (vector? k) (#{:asc :desc} (second k)) (= 2 (count k)))
                         {:expr (first k) :dir (second k)}
                         {:expr k :dir :asc}))
               keys)})

(defn limit
  ([source n] (limit source n nil))
  ([source n offset] (cond-> {:op :limit :source source :n n} offset (assoc :offset offset))))

(defn distinct-rel [source]
  {:op :distinct :source source})

(defn let-rel
  "Binds named relations (compiled to CTEs) that `body` can scan by name."
  [bindings body]
  {:op :let :bindings (vec bindings) :body body})

(defn apply-stage
  "Feeds `source` into the table macro `f` stored in the database, passing `args` after it."
  [source f args]
  {:op :apply :fn f :source source :args (vec args)})

;; ---------------------------------------------------------------------------
;; Schema

(def registry
  {::expr [:or
           :keyword :string :int :double :boolean :nil
           [:and vector? [:cat :keyword [:* [:schema [:ref ::expr]]]]]]
   ::name [:or :keyword :symbol :string]
   ::item [:map [:expr [:ref ::expr]] [:as {:optional true} ::name]]
   ::node [:multi {:dispatch :op}
           [:scan [:map [:op [:= :scan]] [:table ::name] [:alias [:maybe ::name]]
                   [:columns {:optional true} [:vector ::name]]]]
           [:table-fn [:map [:op [:= :table-fn]] [:fn ::name] [:args [:vector [:ref ::expr]]]
                       [:alias [:maybe ::name]] [:columns {:optional true} [:vector ::name]]]]
           [:values [:map [:op [:= :values]] [:rows [:vector [:vector [:ref ::expr]]]]
                     [:alias [:maybe ::name]] [:columns {:optional true} [:vector ::name]]]]
           [:rename [:map [:op [:= :rename]] [:source [:ref ::node]] [:alias ::name]
                     [:columns {:optional true} [:vector ::name]]]]
           [:filter [:map [:op [:= :filter]] [:source [:ref ::node]] [:pred [:ref ::expr]]]]
           [:project [:map [:op [:= :project]] [:source [:ref ::node]] [:items [:vector [:ref ::item]]]]]
           [:join [:map [:op [:= :join]] [:type [:enum :inner :left :right :full :cross]]
                   [:left [:ref ::node]] [:right [:ref ::node]] [:on [:maybe [:ref ::expr]]]]]
           [:aggregate [:map [:op [:= :aggregate]] [:source [:ref ::node]]
                        [:by [:vector [:ref ::expr]]] [:aggs [:vector [:ref ::item]]]]]
           [:order [:map [:op [:= :order]] [:source [:ref ::node]]
                    [:keys [:vector [:map [:expr [:ref ::expr]] [:dir [:enum :asc :desc]]]]]]]
           [:limit [:map [:op [:= :limit]] [:source [:ref ::node]] [:n [:ref ::expr]]
                    [:offset {:optional true} [:ref ::expr]]]]
           [:distinct [:map [:op [:= :distinct]] [:source [:ref ::node]]]]
           [:window [:map [:op [:= :window]] [:source [:ref ::node]] [:items [:vector [:ref ::item]]]]]
           [:let [:map [:op [:= :let]] [:bindings [:vector [:tuple ::name [:ref ::node]]]]
                  [:body [:ref ::node]]]]
           [:apply [:map [:op [:= :apply]] [:fn ::name] [:source [:ref ::node]]
                    [:args [:vector [:ref ::expr]]]]]]})

(def Node (m/schema [:schema {:registry registry} ::node]))

(def ^:private validator (m/validator Node))
(def ^:private explainer (m/explainer Node))

(defn valid? [node] (validator node))

(defn validate!
  "Returns `node`, or throws with a humanized explanation if it is not a well-formed AST."
  [node]
  (when-not (validator node)
    (throw (ex-info "Invalid query AST" {:errors (me/humanize (explainer node)) :node node})))
  node)

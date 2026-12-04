(ns duckdb-lisp.normalize
  "Algebraic simplification of AST nodes: filter fusion, predicate pushdown and projection merging."
  (:require [clojure.set :as set]
            [clojure.string :as str]
            [clojure.walk :as walk]))

(def ^:private aggregate-fns
  #{:sum :count :count-distinct :avg :min :max :string_agg :list :first :last :median :mode :any_value
    :arg_max :arg_min :bool_and :bool_or :stddev :variance})

(defn columns
  "Column keywords referenced by an expression."
  [e]
  (cond
    (= :* e) #{:*}
    (= :else e) #{}
    (keyword? e) #{e}
    (vector? e) (into #{} (mapcat columns) (rest e))
    :else #{}))

(defn- has-aggregate? [e]
  (and (vector? e) (or (contains? aggregate-fns (first e)) (some has-aggregate? (rest e)))))

(defn- conjuncts [pred]
  (if (and (vector? pred) (= :and (first pred))) (mapcat conjuncts (rest pred)) [pred]))

(defn- conjoin [preds]
  (case (count preds) 0 nil 1 (first preds) (into [:and] preds)))

(defn- qualifier [col]
  (let [parts (str/split (name col) #"\.")]
    (when (> (count parts) 1) (keyword (first parts)))))

(defn- unqualified [col]
  (keyword (last (str/split (name col) #"\."))))

(defn aliases
  "Names under which the columns of `node` can be qualified."
  [node]
  (case (:op node)
    (:scan :table-fn :values) (cond-> #{} (:alias node) (conj (:alias node))
                        (and (nil? (:alias node)) (keyword? (:table node))) (conj (:table node)))
    :rename #{(:alias node)}
    (:filter :order :limit :distinct :window) (aliases (:source node))
    :join (set/union (aliases (:left node)) (aliases (:right node)))
    #{}))

(defn- outputs
  "Maps each output column name of a projection to the expression computing it, or nil if unknown."
  [items]
  (when (every? #(or (:as %) (and (keyword? (:expr %)) (not= :* (:expr %)))) items)
    (into {} (map (fn [{e :expr as :as}] [(or as (unqualified e)) e])) items)))

(defn- substitute [e mapping]
  (walk/postwalk #(if (and (keyword? %) (contains? mapping %)) (mapping %) %) e))

(defn- pushable-through-project? [pred items]
  (when-let [outs (outputs items)]
    (let [cols (columns pred)]
      (and (every? #(and (nil? (qualifier %)) (contains? outs %)) cols)
           (not-any? has-aggregate? (map outs cols))))))

(defn- rewrite
  "Applies one rule at the root of `node`, or returns nil."
  [node]
  (let [{:keys [op source]} node]
    (cond
      ;; filter(filter(s, p), q) => filter(s, p AND q)
      (and (= :filter op) (= :filter (:op source)))
      (assoc source :pred (conjoin (concat (conjuncts (:pred source)) (conjuncts (:pred node)))))

      ;; filter(project(s, items), p) => project(filter(s, p'), items)
      (and (= :filter op) (= :project (:op source)) (pushable-through-project? (:pred node) (:items source)))
      (assoc source :source {:op :filter :source (:source source)
                             :pred (substitute (:pred node) (outputs (:items source)))})

      ;; filter(aggregate(s, by, aggs), p) => aggregate(filter(s, p), by, aggs) when p only reads group keys
      (and (= :filter op) (= :aggregate (:op source))
           (let [keys (set (map unqualified (filter keyword? (:by source))))]
             (every? #(and (nil? (qualifier %)) (contains? keys %)) (columns (:pred node)))))
      (assoc source :source {:op :filter :source (:source source) :pred (:pred node)})

      ;; filter(join(l, r), p) => join(filter(l, pl), filter(r, pr)) for conjuncts reading one side only
      (and (= :filter op) (= :join (:op source)))
      (let [{:keys [left right type]} source
            side (fn [pred]
                   (let [quals (set (map qualifier (columns pred)))]
                     (cond
                       (or (contains? quals nil) (empty? quals)) nil
                       (set/subset? quals (aliases left)) :left
                       (set/subset? quals (aliases right)) :right)))
            groups (group-by #(let [s (side %)]
                                (cond (and (= :left s) (#{:inner :left :cross} type)) :left
                                      (and (= :right s) (#{:inner :right :cross} type)) :right
                                      :else :stay))
                             (conjuncts (:pred node)))]
        (when (or (:left groups) (:right groups))
          (let [push (fn [n preds] (if preds {:op :filter :source n :pred (conjoin preds)} n))
                joined (assoc source :left (push left (:left groups)) :right (push right (:right groups)))]
            (if-let [stay (:stay groups)] {:op :filter :source joined :pred (conjoin stay)} joined))))

      ;; project(project(s, inner), outer) => project(s, outer') when outer only reads inner outputs
      (and (= :project op) (= :project (:op source)))
      (when-let [outs (outputs (:items source))]
        (when (and (every? #(contains? outs %) (mapcat (comp columns :expr) (:items node)))
                   (not-any? has-aggregate? (vals outs)))
          {:op :project :source (:source source)
           :items (mapv (fn [{e :expr as :as}]
                          (cond-> {:expr (substitute e outs)}
                            (or as (keyword? e)) (assoc :as (or as (unqualified e)))))
                        (:items node))})))))

(def ^:private child-keys [:source :left :right :body])

(defn normalize
  "Rewrites `node` bottom-up until no rule applies."
  [node]
  (let [node (reduce (fn [n k] (if (map? (get n k)) (update n k normalize) n))
                     (cond-> node
                       (= :let (:op node)) (update :bindings (fn [bs] (mapv (fn [[n q]] [n (normalize q)]) bs))))
                     child-keys)]
    (if-let [rewritten (rewrite node)]
      (recur rewritten)
      node)))

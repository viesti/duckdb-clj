(ns duckdb-lisp.emit
  "Emits SQL for AST nodes, either nesting one subquery per node or flattening stages into one SELECT."
  (:require [clojure.string :as str]))

(defn- quote-ident [s]
  (str "\"" (str/replace s "\"" "\"\"") "\""))

(defn ident
  "Quotes a possibly qualified name such as `:o.amount` or `\"data.csv\"` (strings stay one part)."
  [x]
  (if (string? x)
    (quote-ident x)
    (->> (str/split (name x) #"\.") (map quote-ident) (str/join "."))))

(defn- sql-name [x]
  (str/replace (name x) "-" "_"))

(defn- as-sql
  "Renders ` AS alias` or ` AS alias(col, ...)` for a node with an `:alias`."
  ([node] (as-sql node (:alias node)))
  ([{:keys [columns]} alias]
   (when alias
     (str " AS " (ident alias)
          (when (seq columns) (str "(" (str/join ", " (map ident columns)) ")"))))))

(declare expr window-order)

(defn- infix [op args]
  (str "(" (str/join (str " " op " ") (map expr args)) ")"))

(defn- comparison [op args]
  (let [pairs (map (fn [[a b]] (str "(" (expr a) " " op " " (expr b) ")")) (partition 2 1 args))]
    (if (= 1 (count pairs)) (first pairs) (str "(" (str/join " AND " pairs) ")"))))

(defn- case-expr [op args]
  (let [pairs (partition-all 2 args)
        else? (fn [[test]] (and (= :cond op) (= :else test)))
        checks (take-while #(and (= 2 (count %)) (not (else? %))) pairs)
        tail (drop (count checks) pairs)
        else-val (cond (empty? tail) nil
                       (else? (first tail)) (second (first tail))
                       :else (ffirst tail))]
    (str "CASE"
         (apply str (for [[c v] checks] (str " WHEN " (expr c) " THEN " (expr v))))
         " ELSE " (expr else-val) " END")))

(defn- call [op args]
  (case op
    (:= :< :> :<= :>=) (comparison (name op) args)
    :not= (comparison "<>" args)
    :and (infix "AND" args)
    :or (infix "OR" args)
    :not (str "(NOT " (expr (first args)) ")")
    :nil? (str "(" (expr (first args)) " IS NULL)")
    :some? (str "(" (expr (first args)) " IS NOT NULL)")
    :in (str "(" (expr (first args)) " IN " (expr (second args)) ")")
    :not-in (str "(" (expr (first args)) " NOT IN " (expr (second args)) ")")
    :tuple (str "(" (str/join ", " (map expr args)) ")")
    (:+ :* :/ :%) (infix (name op) args)
    :mod (infix "%" args)
    :- (if (= 1 (count args)) (str "(-" (expr (first args)) ")") (infix "-" args))
    :like (infix "LIKE" args)
    :ilike (infix "ILIKE" args)
    (:if :cond) (case-expr op args)
    :list (str "[" (str/join ", " (map expr args)) "]")
    :over (let [[f [_ & partition] [_ & order]] args]
            (str (expr f) " OVER ("
                 (str/join " " (remove nil? [(when (seq partition) (str "PARTITION BY " (str/join ", " (map expr partition))))
                                              (when (seq order) (str "ORDER BY " (str/join ", " (map window-order order))))]))
                 ")"))
    :lambda (let [[names body] args]
              (str "(lambda " (str/join ", " (map ident names)) ": " (expr body) ")"))
    :struct (str "{" (str/join ", " (for [[k v] (partition 2 args)] (str (expr k) ": " (expr v)))) "}")
    :get (str "(" (expr (first args)) ")[" (expr (second args)) "]")
    :count (if (empty? args) "count(*)" (str "count(" (expr (first args)) ")"))
    :count-distinct (str "count(DISTINCT " (expr (first args)) ")")
    :str (str "concat(" (str/join ", " (map expr args)) ")")
    (str (sql-name op) "(" (str/join ", " (map expr args)) ")")))

(defn- window-order [k]
  (if (and (vector? k) (#{:asc :desc} (first k)))
    (str (expr (second k)) " " (str/upper-case (name (first k))))
    (expr k)))

(defn expr [e]
  (cond
    (= :* e) "*"
    (keyword? e) (ident e)
    (string? e) (str "'" (str/replace e "'" "''") "'")
    (nil? e) "NULL"
    (boolean? e) (if e "TRUE" "FALSE")
    (number? e) (str e)
    (vector? e) (call (first e) (rest e))
    :else (throw (ex-info (str "Cannot emit expression: " (pr-str e)) {:expr e}))))

(defn- item [{e :expr as :as}]
  (cond-> (expr e) as (str " AS " (ident as))))

(defn- order-key [{e :expr dir :dir}]
  (str (expr e) (when (= :desc dir) " DESC")))

(def ^:private join-sql
  {:inner "JOIN" :left "LEFT JOIN" :right "RIGHT JOIN" :full "FULL JOIN" :cross "CROSS JOIN"})

;; ---------------------------------------------------------------------------
;; Naive emission: every node becomes its own SELECT over the previous one.

(defmulti emit-naive :op)

(defn- sub [node] (str "(" (emit-naive node) ")"))

(defmethod emit-naive :scan [{:keys [table] :as node}]
  (str "SELECT * FROM " (ident table) (as-sql node)))

(defmethod emit-naive :table-fn [{f :fn args :args :as node}]
  (str "SELECT * FROM " (sql-name f) "(" (str/join ", " (map expr args)) ")" (as-sql node)))

(defn- values-sql [{:keys [rows] :as node}]
  (str "(VALUES " (str/join ", " (for [row rows] (str "(" (str/join ", " (map expr row)) ")"))) ")"
       (as-sql node)))

(defmethod emit-naive :values [node]
  (str "SELECT * FROM " (values-sql node)))

(defmethod emit-naive :rename [{:keys [source] :as node}]
  (str "SELECT * FROM " (sub source) (as-sql node)))

(defn- source-alias
  "Keeps a scan's alias visible after wrapping, so qualified references like `o.amount` still resolve."
  [node]
  (case (:op node)
    (:scan :table-fn :values :rename) (:alias node)
    (:filter :order :limit :distinct :window) (source-alias (:source node))
    nil))

(declare join-clause)

(defn- from-sub
  "Reads `source` as a subquery, or inlines a join so both of its aliases stay in scope."
  [source]
  (if (= :join (:op source))
    (str " FROM " (join-clause source))
    (str " FROM " (sub source) " AS " (ident (or (source-alias source) :_sub)))))

(defmethod emit-naive :filter [{:keys [source pred]}]
  (str "SELECT *" (from-sub source) " WHERE " (expr pred)))

(defmethod emit-naive :project [{:keys [source items]}]
  (str "SELECT " (str/join ", " (map item items)) (from-sub source)))

(defmethod emit-naive :window [{:keys [source items]}]
  (str "SELECT *, " (str/join ", " (map item items)) (from-sub source)))

(defmethod emit-naive :aggregate [{:keys [source by aggs]}]
  (str "SELECT " (str/join ", " (concat (map expr by) (map item aggs)))
       (from-sub source)
       (when (seq by) (str " GROUP BY " (str/join ", " (map expr by))))))

(defmethod emit-naive :order [{:keys [source keys]}]
  (str "SELECT *" (from-sub source) " ORDER BY " (str/join ", " (map order-key keys))))

(defmethod emit-naive :limit [{:keys [source n offset]}]
  (str "SELECT *" (from-sub source) " LIMIT " (expr n) (when offset (str " OFFSET " (expr offset)))))

(defmethod emit-naive :distinct [{:keys [source]}]
  (str "SELECT DISTINCT *" (from-sub source)))

(defn- join-side [node]
  (str (sub node) " AS " (ident (or (source-alias node) (gensym "_j")))))

(defn- join-clause [{:keys [type left right on]}]
  (str (join-side left) " " (join-sql type) " " (join-side right) (when on (str " ON " (expr on)))))

(defmethod emit-naive :join [node]
  (str "SELECT * FROM " (join-clause node)))

(defmethod emit-naive :let [{:keys [bindings body]}]
  (str "WITH " (str/join ", " (for [[n node] bindings] (str (ident n) " AS " (sub node))))
       " " (emit-naive body)))

(defmethod emit-naive :apply [{f :fn source :source args :args}]
  (let [cte (str "__cljq_" (sql-name (gensym)))]
    (str "WITH " (quote-ident cte) " AS " (sub source)
         " SELECT * FROM " (sql-name f) "(" (str/join ", " (cons (expr cte) (map expr args))) ")")))

;; ---------------------------------------------------------------------------
;; Flattening emission: stages merge into one SELECT while that keeps the meaning,
;; following the same rules as the native extension's transformer.

(defn- star-only? [sel] (nil? (:select sel)))

(defn- plain? [sel]
  (and (star-only? sel) (empty? (:group sel)) (empty? (:order sel)) (nil? (:limit sel)) (not (:distinct sel))))

(declare build)

(defn render [{:keys [with select distinct from where group order limit offset]}]
  (str (when (seq with)
         (str "WITH " (str/join ", " (for [[n q] with] (str (ident n) " AS (" q ")"))) " "))
       "SELECT " (when distinct "DISTINCT ")
       (if select (str/join ", " select) "*")
       " FROM " from
       (when (seq where) (str " WHERE " (str/join " AND " where)))
       (when (seq group) (str " GROUP BY " (str/join ", " group)))
       (when (seq order) (str " ORDER BY " (str/join ", " order)))
       (when limit (str " LIMIT " limit))
       (when offset (str " OFFSET " offset))))

(defn- wrap [sel]
  (let [alias (when (star-only? sel) (:alias sel))]
    {:from (str "(" (render sel) ")" (when alias (str " AS " (ident alias))))
     :alias alias}))

(defn- table-ref [node]
  (let [sel (build node)]
    (if (and (plain? sel) (empty? (:where sel)) (empty? (:with sel)))
      (:from sel)
      (str "(" (render sel) ")" (when-let [a (:alias sel)] (str " AS " (ident a)))))))

(defn build
  "Builds the SELECT clauses for `node` as a map, merging stages where SQL semantics allow."
  [node]
  (case (:op node)
    :scan {:from (str (ident (:table node)) (as-sql node))
           :alias (or (:alias node) (when (keyword? (:table node)) (:table node)))}
    :table-fn {:from (str (sql-name (:fn node)) "(" (str/join ", " (map expr (:args node))) ")"
                          (as-sql node))
               :alias (:alias node)}
    :values {:from (values-sql node) :alias (:alias node)}
    :rename {:from (str "(" (render (build (:source node))) ")" (as-sql node))
             :alias (:alias node)}
    :filter (let [sel (build (:source node))
                  sel (if (plain? sel) sel (wrap sel))]
              (update sel :where (fnil conj []) (expr (:pred node))))
    :project (let [sel (build (:source node))
                   sel (if (and (star-only? sel) (empty? (:group sel)) (not (:distinct sel))) sel (wrap sel))]
               (assoc sel :select (mapv item (:items node))))
    :aggregate (let [sel (build (:source node))
                     sel (if (plain? sel) sel (wrap sel))
                     by (map expr (:by node))]
                 (-> sel
                     (assoc :select (vec (concat by (map item (:aggs node)))) :group (vec by))
                     (dissoc :alias)))
    :window (let [sel (build (:source node))
                  sel (if (plain? sel) sel (wrap sel))]
              (assoc sel :select (into ["*"] (map item (:items node)))))
    :order (let [sel (build (:source node))
                 sel (if (or (seq (:order sel)) (:limit sel)) (wrap sel) sel)]
             (assoc sel :order (mapv order-key (:keys node))))
    :limit (let [sel (build (:source node))
                 sel (if (:limit sel) (wrap sel) sel)]
             (assoc sel :limit (expr (:n node)) :offset (some-> (:offset node) expr)))
    :distinct (let [sel (build (:source node))
                    sel (if (or (seq (:order sel)) (:limit sel) (:distinct sel)) (wrap sel) sel)]
                (assoc sel :distinct true))
    :join (let [sel (build (:left node))
                keeps-left-filter? (#{:inner :left :cross} (:type node))
                sel (if (and (plain? sel) (or (empty? (:where sel)) keeps-left-filter?)) sel (wrap sel))]
            (assoc sel :from (str (:from sel) " " (join-sql (:type node)) " " (table-ref (:right node))
                                  (when-let [on (:on node)] (str " ON " (expr on))))))
    :let (let [ctes (for [[n q] (:bindings node)] [n (render (build q))])]
           (update (build (:body node)) :with #(vec (concat ctes %))))
    :apply (let [cte (keyword (str "__cljq_" (sql-name (gensym))))]
             {:with [[cte (render (build (:source node)))]]
              :from (str (sql-name (:fn node)) "("
                         (str/join ", " (cons (expr (name cte)) (map expr (:args node)))) ")")})))

(defn emit
  "Emits flattened SQL for `node`."
  [node]
  (render (build node)))

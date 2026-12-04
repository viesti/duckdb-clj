(ns duckdb-lisp.macro
  "Expands `defmacro` templates in query forms, following the same rules as the native tokenizer.")

(def ^:private max-depth 100)

(defn definition
  "Returns `[name {:params .. :body ..}]` for a `(defmacro name [params] body)` form."
  [[_ name params body :as form]]
  (when-not (and (= 4 (count form)) (symbol? name) (vector? params) (every? symbol? params))
    (throw (ex-info "Expected (defmacro name [params] body)" {:form form})))
  [name {:params params :body body}])

(defn- substitute [body bindings]
  (cond (and (symbol? body) (contains? bindings body)) (bindings body)
        (seq? body) (apply list (map #(substitute % bindings) body))
        (vector? body) (mapv #(substitute % bindings) body)
        (map? body) (into (empty body) (map (fn [[k v]] [(substitute k bindings) (substitute v bindings)])) body)
        (set? body) (into #{} (map #(substitute % bindings)) body)
        :else body))

(defn expand
  "Expands every macro call in `form`, including a macro used as a stage of `->` or `->>`, where the stages
  before it become its threaded argument."
  ([macros form] (if (empty? macros) form (expand macros form 0)))
  ([macros form depth]
   (when (> depth max-depth)
     (throw (ex-info (str "Macro expansion is nested more than " max-depth " levels deep") {:form form})))
   (let [head (when (seq? form) (first form))
         macro-call? (fn [step] (contains? macros (if (seq? step) (first step) step)))
         again #(expand macros % (inc depth))]
     (cond
       (and ('#{-> ->>} head) (> (count form) 2) (some macro-call? (drop 2 form)))
       (let [steps (vec form)
             i (first (keep-indexed (fn [i s] (when (and (>= i 2) (macro-call? s)) i)) steps))
             threaded (if (= 2 i) (steps 1) (apply list (subvec steps 0 i)))
             step (steps i)
             call (cond (not (seq? step)) (list step threaded)
                        (= '-> head) (apply list (first step) threaded (rest step))
                        :else (apply list (concat step [threaded])))
             more (subvec steps (inc i))]
         (again (if (empty? more) call (apply list head call more))))

       (and (seq? form) (contains? macros head))
       (let [{:keys [params body]} (macros head)
             args (rest form)]
         (when (not= (count args) (count params))
           (throw (ex-info (format "Macro %s takes %d arguments, got %d" head (count params) (count args))
                           {:form form})))
         (again (substitute body (zipmap params args))))

       (seq? form) (apply list (map again form))
       (vector? form) (mapv again form)
       (map? form) (into (empty form) (map (fn [[k v]] [(again k) (again v)])) form)
       (set? form) (into #{} (map again) form)
       :else form))))

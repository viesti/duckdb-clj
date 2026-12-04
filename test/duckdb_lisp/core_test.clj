(ns duckdb-lisp.core-test
  (:require [clojure.test :refer [deftest is testing]]
            [duckdb-lisp.macro :as macro]
            [duckdb-lisp.ast :as ast]
            [duckdb-lisp.core :as c :refer [defquery q]]
            [duckdb-lisp.emit :as emit]
            [duckdb-lisp.normalize :as n]
            [duckdb-lisp.sales-lib :as sales]))

(deftest reads-the-architecture-guide-ast
  (is (= {:op :filter
          :source {:op :scan :table :orders :alias :o}
          :pred [:> :o.amount 100]}
         (q (-> (from orders :as o) (where (> o.amount 100))))))
  (testing "the function constructors build the same nodes"
    (is (= (q (-> (from orders) (where (> amount 100))))
           (-> (c/scan :orders) (c/filter-rel [:> :amount 100]))))))

(defn- are-expr [sql e]
  (is (= sql (emit/expr e))))

(deftest emits-expressions
  (are-expr "(\"a\" = 1)" [:= :a 1])
  (are-expr "((\"a\" < \"b\") AND (\"b\" < 3))" [:< :a :b 3])
  (are-expr "('it''s' IS NULL)" [:nil? "it's"])
  (are-expr "(\"x\" IN (1, 2))" [:in :x [:tuple 1 2]])
  (are-expr "CASE WHEN (\"x\" > 1) THEN 'big' ELSE 'small' END" [:cond [:> :x 1] "big" :else "small"])
  (are-expr "count(*)" [:count])
  (are-expr "date_trunc('month', \"o\".\"created_at\")" [:date-trunc "month" :o.created_at]))

(deftest normalizes
  (testing "adjacent filters fuse"
    (is (= [:and [:> :a 1] [:< :a 5]]
           (:pred (n/normalize (q (-> (from t) (where (> a 1)) (where (< a 5)))))))))
  (testing "filters move below projections, renaming through aliases"
    (is (= {:op :project
            :source {:op :filter :source {:op :scan :table :t :alias nil} :pred [:> [:* :a 2] 10]}
            :items [{:expr [:* :a 2] :as :b}]}
           (n/normalize (q (-> (from t) (select [b (* a 2)]) (where (> b 10))))))))
  (testing "filters on aggregates stay above the aggregate"
    (is (= :filter (:op (n/normalize (q (-> (from t) (aggregate [k] [s (sum v)]) (where (> s 1)))))))))
  (testing "filters on group keys move below the aggregate"
    (is (= :aggregate (:op (n/normalize (q (-> (from t) (aggregate [k] [s (sum v)]) (where (= k 1)))))))))
  (testing "join conjuncts move to the side they read"
    (let [node (n/normalize (q (-> (from a :as x) (join (from b :as y) (= x.id y.id))
                                   (where (and (= x.k 1) (= y.k 2) (= x.v y.v))))))]
      (is (= :filter (:op node)))
      (is (= [:= :x.v :y.v] (:pred node)))
      (is (= [:= :x.k 1] (get-in node [:source :left :pred])))
      (is (= [:= :y.k 2] (get-in node [:source :right :pred])))))
  (testing "a left join keeps filters on its right side above the join"
    (let [node (n/normalize (q (-> (from a :as x) (left-join (from b :as y) (= x.id y.id)) (where (= y.k 2)))))]
      (is (= :filter (:op node)))))
  (testing "projections merge"
    (is (= [{:expr [:+ [:* :a 2] 1] :as :c}]
           (:items (n/normalize (q (-> (from t) (select [b (* a 2)]) (select [c (+ b 1)])))))))))

(deftest rejects-maps-as-select-items
  (is (thrown-with-msg? clojure.lang.ExceptionInfo #"binding vector"
                        (q (-> (from t) (select {:b (* a 2)}))))))

(deftest renames-columns-with-a-column-list
  (is (= "SELECT * FROM \"data.csv\" AS \"r\"(\"sensor\", \"read_at\")"
         (c/sql (q (from "data.csv" :as r [sensor read-at])))))
  (is (= "SELECT * FROM generate_series(1, 3) AS \"g\"(\"n\")"
         (c/sql (q (from (generate-series 1 3) :as g [n])))))
  (is (thrown-with-msg? clojure.lang.ExceptionInfo #"Expected \(from source\)"
                        (c/read-query '(from t [a])))))

(deftest reads-inline-rows
  (is (= "SELECT * FROM (VALUES (1, 'eu'), (2, NULL)) AS \"o\"(\"id\", \"region\")"
         (c/sql (q (from [[1 "eu"] [2 nil]] :as o [id region])))))
  (is (thrown-with-msg? clojure.lang.ExceptionInfo #"same number of values"
                        (c/read-query '(from [[1 2] [3]]))))
  (is (thrown-with-msg? clojure.lang.ExceptionInfo #"vector of row vectors"
                        (c/read-query '(from [1 2])))))

(deftest reads-sets-as-membership-tests
  (is (= "SELECT * FROM \"t\" WHERE (\"region\" IN ('eu', 'us'))"
         (c/sql (q (-> (from t) (where (#{"us" "eu"} region)))))))
  (is (= (c/sql (q (-> (from t) (where (in region #{"eu"})))))
         (c/sql (q (-> (from t) #_(select a) (where (in region ["eu"])))))))
  (is (thrown-with-msg? clojure.lang.ExceptionInfo #"one value"
                        (c/read-query '(-> (from t) (where (#{1} a b)))))))

(deftest reads-nested-data-and-accessors
  (is (= (str "SELECT [1, 2] AS \"l\", {'a_b': 1, 'c d': 'x'} AS \"s\", ((\"p\")['address'])['city'] AS \"city\", "
              "(\"p\")[1] AS \"first\", coalesce((\"m\")['k'], 0) AS \"k\", ((2 * 3) + 1) AS \"n\" FROM \"t\"")
         (c/sql (q (-> (from t) (select [l [1 2] s {:a-b 1 "c d" "x"} city (-> p :address :city)
                                          first (get p 0) k (get m "k" 0) n (-> 2 (* 3) (+ 1))]))))))
  (is (= "SELECT from_json(\"doc\", '{\"id\":\"INTEGER\",\"tags\":[\"VARCHAR\"]}') FROM \"t\""
         (c/sql (q (-> (from t) (select (from-json doc {:id :int :tags [:string]})))))))
  (is (thrown-with-msg? clojure.lang.ExceptionInfo #"only allowed as a membership test"
                        (c/read-query '(-> (from t) (select [s #{1}])))))
  (is (thrown-with-msg? clojure.lang.ExceptionInfo #"one field of one value"
                        (c/read-query '(-> (from t) (select (:a x y)))))))

(deftest reads-functions-over-lists
  (is (= (str "SELECT list_transform(\"xs\", (lambda \"__p1\": (\"__p1\" * 2))) AS \"a\", "
              "list_filter(\"xs\", (lambda \"__p1\": (NOT (\"__p1\")['ok']))) AS \"b\", "
              "list_reduce(\"xs\", (lambda \"acc\", \"x\": (\"acc\" + \"x\")), 0) AS \"c\" FROM \"t\"")
         (c/sql (q (-> (from t) (select [a (map #(* % 2) xs) b (remove :ok xs)
                                          c (reduce (fn [acc x] (+ acc x)) 0 xs)]))))))
  (is (thrown-with-msg? clojure.lang.ExceptionInfo #"Expected a function"
                        (c/read-query '(-> (from t) (select (map 1 xs)))))))

(deftest reads-window-stages
  (is (= (str "SELECT * FROM (SELECT *, row_number() OVER (PARTITION BY \"k\" ORDER BY \"ts\" DESC) AS \"rn\", "
              "(\"v\" - lag(\"v\") OVER (PARTITION BY \"k\" ORDER BY \"ts\" DESC)) AS \"delta\" FROM \"t\") "
              "WHERE (\"rn\" = 1)")
         (c/sql (q (-> (from t) (window [k] [(desc ts)] [rn (row-number) delta (- v (lag v))])
                       (where (= rn 1))))))))

(deftest expands-macros
  (let [macros (into {} (map macro/definition)
                     '[(defmacro top-n [rel col n] (-> (from rel) (order-by (desc col)) (limit n)))
                       (defmacro between? [x lo hi] (and (>= x lo) (<= x hi)))
                       (defmacro cheap [rel] (-> (from rel) (where (between? price 0 10))))])]
    (is (= '(-> (-> (from (-> (from t) (where (> a 1)))) (order-by (desc a)) (limit 3)) (select a))
           (macro/expand macros '(-> (from t) (where (> a 1)) (top-n a 3) (select a)))))
    (is (= '(-> (from (from t)) (where (and (>= price 0) (<= price 10))))
           (macro/expand macros '(cheap (from t)))))
    (is (= '(-> (from (from t)) (where (and (>= price 0) (<= price 10))))
           (macro/expand macros '(-> (from t) cheap))))
    (is (thrown-with-msg? clojure.lang.ExceptionInfo #"takes 3 arguments, got 2"
                          (macro/expand macros '(top-n t a))))))

(deftest flattens-stages-into-one-select
  (is (= (str "SELECT \"region\", sum(\"amount\") AS \"total\" FROM \"orders\" AS \"o\" "
              "WHERE (\"status\" = 'active') GROUP BY \"region\" ORDER BY \"total\" DESC LIMIT 3")
         (c/sql (q (-> (from orders :as o) (where (= status "active"))
                       (aggregate [region] [total (sum amount)]) (order-by (desc total)) (limit 3)))))))

(deftest substitutes-locals-and-composes-stages
  (let [min-amount 500]
    (is (= [:> :amount 500] (:pred (q (-> (from orders) (where (> amount min-amount))))))))
  (testing "stages defined in another namespace resolve through its alias"
    (let [node (q (-> (from orders) (sales/active) (sales/at-least 100) (sales/region-totals)))]
      (is (= :order (:op node)))
      (is (= [:>= :amount 100] (get-in node [:source :source :pred])))))
  (testing "a query value can be read from like a table"
    (let [base (sales/orders-with-customers)]
      (is (= :project (:op (:source (q (-> (from base) (where (= region "eu")))))))))))

(defquery big-orders [threshold]
  (-> (from orders) (where (> amount threshold))))

(deftest defines-parametrised-queries
  (is (= [:> :amount 42] (:pred (big-orders 42)))))

(deftest validates-ast
  (is (ast/valid? (big-orders 1)))
  (is (thrown-with-msg? clojure.lang.ExceptionInfo #"Invalid query AST"
                        (ast/validate! {:op :filter :source {:op :scan :table :t :alias nil} :pred {:bad 1}}))))

(deftest emits-module-statements
  (is (= ["CREATE OR REPLACE VIEW \"v\" AS SELECT * FROM \"t\""
          "CREATE OR REPLACE MACRO \"f\"(\"rel\", \"n\") AS TABLE SELECT * FROM query_table(\"rel\") WHERE (\"x\" > \"n\")"
          "CREATE OR REPLACE MACRO \"g\"(\"x\") AS (\"x\" * 2)"]
         (mapv c/statement-sql (c/read-forms "(def v (from t));
                                              (defn f [rel n] (-> (from rel) (where (> x n))));
                                              (defn g [x] (* x 2));")))))

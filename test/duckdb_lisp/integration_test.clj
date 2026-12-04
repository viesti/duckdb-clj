(ns duckdb-lisp.integration-test
  "Runs the same query text through the host compiler and the native `clojure` dialect and compares results."
  (:require [clojure.java.io :as io]
            [clojure.string :as str]
            [clojure.test :refer [deftest is testing use-fixtures]]
            [duckdb-lisp.core :as c]
            [duckdb-lisp.db :as db]
            [next.jdbc :as jdbc]
            [next.jdbc.result-set :as rs]))

(def ^:dynamic *conn* nil)

(def native? (.exists (io/file db/extension-path)))

(defn- run-sql-file [conn path]
  (doseq [stmt (str/split (slurp path) #";\s*\n")
          :when (not (str/blank? stmt))]
    (jdbc/execute! conn [stmt])))

(use-fixtures :each
  (fn [t]
    (with-open [conn (db/connect {:native? native?})]
      (run-sql-file conn "examples/fixtures.sql")
      (binding [*conn* conn] (t)))))

(def queries
  ["(from orders)"
   "(-> (from orders) (where (> amount 100)) (select id [double-amount (* amount 2)]) (order-by id))"
   "(-> (from orders :as o) (join (from customers :as c) (= o.customer-id c.id))
        (where (and (= o.status \"active\") (not= c.region \"us\")))
        (aggregate [c.name] [total (sum o.amount) n (count)]) (order-by name))"
   "(-> (from orders) (aggregate [status] [n (count) biggest (max amount)]) (where (> n 1)))"
   "(-> (from orders) (select status) (distinct) (order-by status))"
   "(-> (from orders) (order-by (desc amount)) (limit 2 1))"
   "(-> (from orders :as o) (left-join (from customers :as c) (and (= o.customer-id c.id) (= c.region \"eu\")))
        (select o.id [customer c.name]) (order-by id))"
   "(let [eu (-> (from customers) (where (= region \"eu\")))
          eu-orders (-> (from orders :as o) (join (from eu :as e) (= o.customer-id e.id)))]
      (-> (from eu-orders) (aggregate [name] [total (sum amount)])))"
   "(-> (from orders) (where (in status [\"active\" \"pending\"]))
        (select id [size (cond (> amount 1000) \"big\" (> amount 100) \"mid\" :else \"small\")]) (order-by id))"
   "(-> (from (range 5)) (where (some? range)) (select [sq (* range range) label (str \"n\" range)]))"
   "(-> (from \"examples/readings.csv\" :as r [sensor at celsius])
        (where (> r.celsius 19)) (aggregate [sensor] [avg-c (avg celsius)]) (order-by sensor))"
   "(-> (from (generate-series 1 3) :as g [n]) (join (from orders :as o [order-id]) (= g.n (- o.order-id 9)))
        (select n o.amount))"
   "(-> (from [[1 \"eu\" 120] [2 \"us\" 80] [3 \"eu\" 300]] :as o [id region amount])
        (aggregate [region] [total (sum amount)]))"
   "(-> (from [[10 \"gold\"] [11 \"silver\"]] :as t [order-id tier]) (join (from orders :as o) (= t.order-id o.id))
        (select tier o.amount))"
   "(from [[1 \"a\" true] [2 \"b\" nil]] :as t [id])"
   "(-> (from customers)
        #_(where (= region \"eu\"))
        (where (and (#{\"eu\" \"us\"} region) (not-in id #{2})))
        #_ #_ (limit 1) (select region)
        (select id name))"
   "(-> (from [[1 {:name \"Ada\" :tags [\"admin\" \"ops\"] :address {:city \"Oulu\"}}]] :as u [id profile])
        (select id [name (:name profile) city (get-in profile [:address :city])
                    first-tag (get-in profile [:tags 0]) city2 (-> profile :address :city)]))"
   "(-> (from [[1 (zipmap [\"plan\"] [\"pro\"])] [2 (zipmap [\"seats\"] [\"3\"])]] :as u [id settings])
        (select id [plan (get settings \"plan\" \"free\")]))"
   "(-> (from [[1 (json-object \"plan\" \"pro\" \"seats\" 5 \"owner\" (json-object \"email\" \"a@x.io\"))]] :as t [id doc])
        (select id [acct (from-json doc {:plan :string :seats :int :owner {:email :string}})
                    email (get-in doc [\"owner\" \"email\"])])
        (select [plan (:plan acct) seats (+ (:seats acct) 1) owner (-> acct :owner :email)]))"
   "(-> (from (range 3))
        (select [n (len [range (+ range 1) 7]) k (:a-b {:a-b range \"c d\" [1 2]}) second (get [10 20 30] 1)
                 th (-> range (* 2) (+ 1)) tl (->> 2 (- 10))]))"
   "(-> (from [[1 [{:name \"Ada\" :role \"admin\"} {:name \"Bob\" :role \"dev\"} {:name \"Cy\" :role \"admin\"}] [3 4 5]]]
           :as t [id members amounts])
        (select id [admins (len (filter #(= (:role %) \"admin\") members))
                    names (array-to-string (->> members (map :name) (map upper)) \",\")
                    devs (array-to-string (->> members (remove #(= (:role %) \"admin\")) (map :name)) \",\")
                    total (reduce + amounts) total10 (reduce + 10 amounts)
                    squares (reduce (fn [acc x] (+ acc (* x x))) 0 amounts)
                    odd (len (filter #(= 1 (mod % 2)) amounts))]))"
   "(-> (from orders :as o)
        (join (from customers :as c) (= o.customer-id c.id))
        (window [region] [(desc amount)]
                [rank (rank) running (sum amount) prev (lag amount) delta (- amount (lag amount)) n (count)])
        (where (<= rank 2))
        (select region id amount rank running prev delta n))"
   "(-> (from orders) (where (= status \"active\"))
        (window [] [id] [rn (row-number) share (round (/ amount (sum amount)) 2) cnt (count-distinct customer-id)]))"
   "(-> (from orders) (aggregate [status] [total (sum amount)]) (window [] [(desc total)] [r (rank)]))"])

(defn- host [q] (db/execute! *conn* (c/sql (c/read-query (read-string q)))))
(defn- host-naive [q] (db/execute! *conn* (c/sql-naive (c/read-query (read-string q)))))
(defn- native [q] (db/execute-native! *conn* q))
(defn- rows [rs] (sort-by pr-str rs))

(deftest host-emitters-agree
  (doseq [q queries]
    (testing q
      (is (= (rows (host q)) (rows (db/execute! *conn* (c/sql (c/read-query (read-string q)) {:normalize? false})))))
      (when-not (str/includes? q "join")
        (is (= (rows (host q)) (rows (host-naive q))))))))

(deftest native-dialect-agrees-with-host
  (when native?
    (doseq [q queries]
      (testing q
        (is (= (rows (host q)) (rows (native q))))))))

(deftest named-columns-keep-source-order
  (let [q "(-> (from (range 1)) (select [a 1 b 2 c 3 d 4 e 5 f 6 g 7 h 8 i 9 j 10]))"
        expected [:a :b :c :d :e :f :g :h :i :j]]
    (is (= expected (first (jdbc/execute! *conn* [(c/sql (c/read-query (read-string q)))]
                                          {:builder-fn rs/as-unqualified-arrays}))))
    (when native?
      (jdbc/execute! *conn* ["SET current_dialect = 'clojure'"])
      (try
        (is (= expected (first (jdbc/execute! *conn* [q] {:builder-fn rs/as-unqualified-arrays}))))
        (finally (jdbc/execute! *conn* ["RESET current_dialect"]))))))

(deftest normalization-preserves-plans
  (testing "DuckDB plans the naive and the normalized SQL identically"
    (let [form '(-> (from orders :as o)
                    (join (from customers :as c) (= o.customer-id c.id))
                    (where (and (= status "active") (= region "eu")))
                    (aggregate [name] [total-sales (sum amount) n (count)])
                    (where (> total-sales 100))
                    (order-by (desc total-sales))
                    (limit 5))
          node (c/read-query form)]
      (is (= (db/explain *conn* (c/sql-naive node)) (db/explain *conn* (c/sql node)))))))

(defn- module-statements
  "Splits module source into top-level forms, each kept as raw text."
  [source]
  (->> (str/split source #";\s*(\n|$)")
       (map #(str/join "\n" (remove (fn [l] (str/starts-with? (str/trim l) ";;")) (str/split-lines %))))
       (remove str/blank?)))

(def ^:private macro-defs
  ["(defmacro between? [x lo hi] (and (>= x lo) (<= x hi)))"
   "(defmacro latest-per [rel key ts]
      (-> (from rel) (window [key] [(desc ts)] [rn (row-number)]) (where (= rn 1))))"
   "(defmacro active [rel] (-> (from rel) (where (= status \"active\"))))"])

(deftest macros-expand-on-both-sides
  (doseq [d macro-defs] (c/define-macro! (read-string d)))
  (doseq [q ["(-> (from orders) (where (between? amount 50 500)) (select id amount))"
             "(-> (from orders) active (latest-per customer-id amount) (select customer-id id amount))"
             "(-> (from orders) (active) (aggregate [] [n (count)]))"]]
    (testing q
      (is (seq (host q)))
      (when native?
        (is (= (rows (host q)) (rows (native (str (str/join ";\n" macro-defs) ";\n" q)))))))))

(deftest modules-load-on-both-sides
  (let [query "(-> (from active-orders) (big-spenders 900) (select id [gross (with-vat amount)]) (order-by id))"]
    (db/load-module! *conn* "examples/sales.cljq")
    (let [host-rows (host query)
          region-rows (db/execute! *conn* "SELECT * FROM orders_by_region(100)")]
      (is (= [13 15] (map :id host-rows)))
      (is (= ["apac" "us" "eu"] (map :region region-rows)))
      (when native?
        (jdbc/execute! *conn* ["DROP VIEW active_orders"])
        (jdbc/execute! *conn* ["DROP MACRO TABLE big_spenders"])
        (doseq [stmt (module-statements (slurp "examples/sales.cljq"))]
          (db/execute-native! *conn* stmt))
        (is (= host-rows (native query)))
        (is (= region-rows (native "(from (orders-by-region 100))")))
        (let [top "(-> (from active-orders) (top-n amount 2) (select id amount))"]
          (is (= [15 13] (map :id (host top))))
          (is (= (host top) (native top))))))))

(deftest sql-runs-inside-the-dialect
  (when native?
    (db/execute-native! *conn* "CREATE TABLE notes AS SELECT * FROM (VALUES (1, 'a; b'), (2, 'c')) t(id, body)")
    (is (= [{:id 1 :body "a; b"}]
           (db/execute-native! *conn* "SELECT id, body FROM notes WHERE body LIKE '%;%'")))
    (is (= [{:id 2}] (db/execute-native! *conn* "(-> (from notes) (where (= body \"c\")) (select id))")))))

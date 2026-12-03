(ns duckdb-lisp.sales-lib
  "A library of reusable stages and queries, composed from another namespace in the tests."
  (:require [duckdb-lisp.core :refer [defquery defstage]]))

(defstage active []
  (where (= status "active")))

(defstage at-least [min-amount]
  (where (>= amount min-amount)))

(defstage region-totals []
  (aggregate [region] [total-sales (sum amount) order-count (count)])
  (order-by (desc total-sales)))

(defquery orders-with-customers []
  (-> (from orders :as o)
      (join (from customers :as c) (= o.customer-id c.id))
      (select o.id o.amount o.status c.name c.region)))

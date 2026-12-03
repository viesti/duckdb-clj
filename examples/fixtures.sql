CREATE OR REPLACE TABLE customers AS SELECT * FROM (VALUES (1, 'Ada', 'eu'), (2, 'Bob', 'us'), (3, 'Cy', 'apac')) t(id, name, region);
CREATE OR REPLACE TABLE orders AS SELECT * FROM (VALUES
  (10, 1, 120, 'active'), (11, 1, 80, 'active'), (12, 2, 300, 'cancelled'),
  (13, 2, 950, 'active'), (14, 3, 40, 'active'), (15, 3, 15000, 'active')) t(id, customer_id, amount, status);

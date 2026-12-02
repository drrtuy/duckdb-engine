--echo # NewOrder
SELECT @v:=1, w_tax FROM warehouse WHERE w_id = 2;
SELECT @v:=1, d_next_o_id, d_tax FROM district WHERE d_w_id = 2 AND d_id = 7;
UPDATE district SET d_next_o_id = d_next_o_id + 1 WHERE d_w_id = 2 AND d_id = 7;
SELECT @v:=1, c_discount, c_last, c_credit FROM customer WHERE c_w_id = 2 AND c_d_id = 7 AND c_id = 12;
INSERT INTO oorder VALUES (2, 7, 31, 12, NULL, 3, '2020-03-01 00:00:00');
INSERT INTO new_order VALUES (2, 7, 31);
SELECT @v:=1, i_price, i_name FROM item WHERE i_id = 77;
SELECT @v:=1, s_quantity FROM stock WHERE s_i_id = 77 AND s_w_id = 2;
UPDATE stock SET s_quantity = s_quantity - 5, s_ytd = s_ytd + 5, s_order_cnt = s_order_cnt + 1 WHERE s_i_id = 77 AND s_w_id = 2;
INSERT INTO order_line VALUES (2, 7, 31, 1, 77, NULL, 12.50, 2, 5), (2, 7, 31, 2, 78, NULL, 3.10, 2, 5), (2, 7, 31, 3, 79, NULL, 7.00, 2, 5);
--echo # Payment
UPDATE warehouse SET w_ytd = w_ytd + 100.25 WHERE w_id = 1;
UPDATE district SET d_ytd = d_ytd + 100.25 WHERE d_w_id = 1 AND d_id = 3;
SELECT @v:=1, c_id, c_first, c_last FROM customer WHERE c_w_id = 1 AND c_d_id = 3 AND c_last = 'barbarable' ORDER BY c_first, c_id;
SELECT @v:=1, c_id, c_first FROM customer WHERE c_w_id = 1 AND c_d_id = 3 AND c_last = 'ablepres' ORDER BY c_first, c_id;
UPDATE customer SET c_balance = c_balance - 100.25 WHERE c_w_id = 1 AND c_d_id = 3 AND c_id = 5;
--echo # OrderStatus
SELECT @v:=1, o_id, o_carrier_id, o_entry_d FROM oorder WHERE o_w_id = 1 AND o_d_id = 4 AND o_c_id = 8 ORDER BY o_id DESC LIMIT 1;
SELECT @v:=1, ol_i_id, ol_supply_w_id, ol_quantity, ol_amount, ol_delivery_d FROM order_line WHERE ol_o_id = 13 AND ol_d_id = 4 AND ol_w_id = 1 ORDER BY ol_number;
--echo # Delivery
SELECT @v:=1, no_o_id FROM new_order WHERE no_d_id = 5 AND no_w_id = 1 ORDER BY no_o_id ASC LIMIT 1;
DELETE FROM new_order WHERE no_o_id = 21 AND no_d_id = 5 AND no_w_id = 1;
SELECT @v:=1, o_c_id FROM oorder WHERE o_id = 21 AND o_d_id = 5 AND o_w_id = 1;
UPDATE oorder SET o_carrier_id = 3 WHERE o_id = 21 AND o_d_id = 5 AND o_w_id = 1;
UPDATE order_line SET ol_delivery_d = '2020-03-02 00:00:00' WHERE ol_o_id = 21 AND ol_d_id = 5 AND ol_w_id = 1;
SELECT @v:=1, SUM(ol_amount) FROM order_line WHERE ol_o_id = 21 AND ol_d_id = 5 AND ol_w_id = 1;
UPDATE customer SET c_balance = c_balance + 10 WHERE c_id = 14 AND c_d_id = 5 AND c_w_id = 1;
--echo # StockLevel
SELECT @v:=1, COUNT(DISTINCT (s_i_id)) FROM order_line, stock WHERE ol_w_id = 2 AND ol_d_id = 7 AND ol_o_id < 32 AND ol_o_id >= 12 AND s_w_id = 2 AND s_i_id = ol_i_id AND s_quantity < 50;
SET join_cache_level = 6;
SELECT @v:=1, COUNT(DISTINCT (s_i_id)) FROM order_line STRAIGHT_JOIN stock FORCE INDEX (PRIMARY) ON s_w_id = ol_w_id AND s_i_id = ol_i_id WHERE ol_w_id = 2 AND ol_d_id = 7 AND ol_o_id < 32 AND ol_o_id >= 12 AND s_quantity < 50;
SELECT @v:=1, COUNT(*), SUM(ol_amount), SUM(c_balance) FROM order_line STRAIGHT_JOIN oorder FORCE INDEX (PRIMARY) ON o_w_id = ol_w_id AND o_d_id = ol_d_id AND o_id = ol_o_id STRAIGHT_JOIN customer FORCE INDEX (PRIMARY) ON c_w_id = o_w_id AND c_d_id = o_d_id AND c_id = o_c_id WHERE ol_w_id = 1;
SET join_cache_level = DEFAULT;
--echo # final state
SELECT @v:=1, COUNT(*), SUM(d_next_o_id), SUM(d_ytd) FROM district;
SELECT @v:=1, COUNT(*), SUM(s_quantity), SUM(s_order_cnt) FROM stock;
SELECT @v:=1, COUNT(*), SUM(c_balance) FROM customer;
SELECT @v:=1, COUNT(*), SUM(o_carrier_id) FROM oorder;
SELECT @v:=1, COUNT(*), SUM(no_o_id) FROM new_order;
SELECT @v:=1, COUNT(*), SUM(ol_amount), COUNT(ol_delivery_d) FROM order_line;

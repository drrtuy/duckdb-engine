--let $pushed0= query_get_value(SHOW GLOBAL STATUS LIKE 'Duckdb_select_pushdowns', Value, 1)
--let $looked0= query_get_value(SHOW GLOBAL STATUS LIKE 'Duckdb_index_lookups', Value, 1)
--disable_query_log
--disable_result_log
eval $query;
--enable_result_log
--enable_query_log
--let $pushed1= query_get_value(SHOW GLOBAL STATUS LIKE 'Duckdb_select_pushdowns', Value, 1)
--let $looked1= query_get_value(SHOW GLOBAL STATUS LIKE 'Duckdb_index_lookups', Value, 1)
--let $path= handler, no index lookup
if ($looked1 != $looked0)
{
  --let $path= handler, index lookup
}
if ($pushed1 != $pushed0)
{
  --let $path= pushed down
}
--echo $query: $path

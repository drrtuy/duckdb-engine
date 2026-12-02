if ($engine == DuckDB)
{
  --let $rw_u= query_get_value(SHOW GLOBAL STATUS LIKE 'Duckdb_rows_update_by_key', Value, 1)
  --let $rw_d= query_get_value(SHOW GLOBAL STATUS LIKE 'Duckdb_rows_delete_by_key', Value, 1)
  --let $rw_du= `SELECT $rw_u - $rw_u0`
  --let $rw_dd= `SELECT $rw_d - $rw_d0`
  --echo # by key: updated $rw_du, deleted $rw_dd
  --let $rw_u0= $rw_u
  --let $rw_d0= $rw_d
}

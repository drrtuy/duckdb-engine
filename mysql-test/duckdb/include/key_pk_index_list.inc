if ($engine == DuckDB)
{
  SELECT run_in_duckdb("SELECT table_name, index_name, expressions FROM duckdb_indexes() WHERE schema_name = 'key_d' ORDER BY ALL") AS duckdb_indexes;
}

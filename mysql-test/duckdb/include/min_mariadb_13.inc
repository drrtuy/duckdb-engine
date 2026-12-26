if (`SELECT SUBSTRING_INDEX(VERSION(), '.', 1) < 13`)
{
  --skip Needs syntax or behaviour of MariaDB 13
}

--exec $MYSQL d_both < $both_sql > $MYSQLTEST_VARDIR/tmp/duckdb.out 2>&1
--exec $MYSQL i_both < $both_sql > $MYSQLTEST_VARDIR/tmp/innodb.out 2>&1
--perl
open(my $f, '<', "$ENV{MYSQLTEST_VARDIR}/tmp/duckdb.out") or die $!;
my @lines = <$f>;
die "no rows\n" unless @lines;
print "lines of output: ", scalar(@lines), "\n";
EOF
--diff_files $MYSQLTEST_VARDIR/tmp/innodb.out $MYSQLTEST_VARDIR/tmp/duckdb.out

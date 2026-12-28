#!/bin/bash
# SPDX-License-Identifier: EUPL-1.2
# xampp.sh: the unmodified Apache, PHP and MariaDB of XAMPP for Windows, run by winstart. Not part of
# "make check": XAMPP is not in this tree, see ../SERVERS.md for the preparation.
#   W=winstart RXWIN_HOME=C-DRIVE X=C-DRIVE/xampp O=OUTPUT-DIRECTORY [MODE=-X] bash xampp.sh
# MODE=-X: Apache as one process; without it a parent and a child, as usual.
# It writes into XAMPP's htdocs and into the database "test".
export LC_ALL=C; mkdir -p $O; cd $X; HP=8099; MP=3399; bad=0
say() { echo "XA $*"; }
ok() { if [ "$1" = 0 ]; then say "ok   $2"; else say "FAIL $2"; bad=$((bad+1)); fi; }
port() { for i in $(seq ${2:-120}); do (echo > /dev/tcp/127.0.0.1/$1) 2>/dev/null && return 0; sleep .5; done; return 1; }
gone() { for i in $(seq 120); do kill -0 $1 2>/dev/null || return 0; sleep .5; done; return 1; }
cat > htdocs/db.php <<'P'
<?php
mysqli_report(MYSQLI_REPORT_ERROR | MYSQLI_REPORT_STRICT);
try {
	$d = new mysqli("127.0.0.1", "root", "", "test", 3399);
	if (isset($_GET["add"])) { $s = $d->prepare("insert into page(v) values(?)"); $v = $_GET["add"]; $s->bind_param("s", $v); $s->execute(); }
	echo "rows:"; foreach ($d->query("select id, v from page order by id") as $r) echo " $r[id]=$r[v]"; echo " end\n";
	$p = new PDO("mysql:host=127.0.0.1;port=3399;dbname=test", "root", ""); echo "count ", $p->query("select count(*) from page")->fetchColumn(), "\n";
} catch (Throwable $e) { http_response_code(500); echo get_class($e), " ", $e->getMessage(), "\n"; }
P
printf '<h1>static ok</h1>\n' > htdocs/s.html
head -c 3000000 /dev/zero | tr '\0' 'x' > htdocs/big.bin
$W php/php.exe -n -v 2>/dev/null | head -1 | grep -q "PHP 8.2.12"; ok $? "php.exe -v"
[ "$($W php/php.exe -n -r 'echo array_sum(range(1,1000));' 2>/dev/null)" = 500500 ]; ok $? "php.exe script"
sql() { $W mysql/bin/mysql.exe -h 127.0.0.1 -P $MP -u root -N -B -e "$1" 2>&1 | tr -d '\r'; }
db_up() { $W mysql/bin/mysqld.exe '--defaults-file=C:\xampp\mysql\bin\my.ini' --standalone --bind-address=127.0.0.1 --port=$MP --console > $O/mysqld-$1.txt 2>&1 & DB=$!; port $MP; ok $? "mysqld listens ($1)"; }
db_down() { $W mysql/bin/mysqladmin.exe -h 127.0.0.1 -P $MP -u root shutdown > $O/admin.txt 2>&1; ok $? "mysqladmin shutdown ($1)"; gone $DB; ok $? "mysqld ended ($1)"; }
rm -f apache/logs/*.log apache/logs/httpd.pid
db_up 1
sql "drop table if exists test.page; create table test.page(id int primary key auto_increment, v varchar(99)) engine=innodb; insert into test.page(v) values('one'),('two')"
[ "$(sql 'select count(*) from test.page')" = 2 ]; ok $? "table made and read by mysql.exe"
(cd apache; exec $W bin/httpd.exe $MODE -f conf/xa.conf) > $O/httpd.txt 2>&1 & WEB=$!
port $HP; ok $? "httpd listens"
get() { curl -s -m 30 "http://127.0.0.1:$HP/$1"; }
[ "$(get s.html)" = "<h1>static ok</h1>" ]; ok $? "static page"
[ "$(get big.bin | cksum)" = "$(cksum < htdocs/big.bin)" ]; ok $? "3 MB file whole"
get db.php?add=three > $O/db1.txt; grep -q "1=one 2=two 3=three end" $O/db1.txt && grep -q "count 3" $O/db1.txt; ok $? "PHP page reads and writes the table: $(tr '\n' ' ' < $O/db1.txt | head -c 200)"
[ "$(curl -sk -m 30 https://127.0.0.1:8443/big.bin | cksum)" = "$(cksum < htdocs/big.bin)" ]; ok $? "3 MB file over https"
[ "$(curl -sk -m 30 https://127.0.0.1:8443/db.php | grep -c '1=one 2=two')" = 1 ]; ok $? "PHP page over https"
db_down 1; [ "$(curl -s -m 30 -o /dev/null -w '%{http_code}' http://127.0.0.1:$HP/db.php)" = 500 ]; ok $? "page tells that the database is gone"
db_up 2; get db.php > $O/db2.txt; grep -q "1=one 2=two 3=three end" $O/db2.txt; ok $? "table survives stop and start"
T=$(date +%s%N); for i in $(seq 100); do get db.php; done | grep -c "3=three end" > $O/n1; say "100 pages one after another: $(( ($(date +%s%N)-T)/100000 )) us each"; [ $(cat $O/n1) = 100 ]; ok $? "100 pages, all right"
T=$(date +%s%N); seq 400 | xargs -P 16 -I{} curl -s -m 60 "http://127.0.0.1:$HP/db.php?n={}" | grep -c "3=three end" > $O/n2; say "400 pages, 16 at a time: $(( ($(date +%s%N)-T)/1000000 )) ms"; [ $(cat $O/n2) = 400 ]; ok $? "400 pages at 16 at a time ($(cat $O/n2))"
KIDS=$(pgrep -P $WEB)
if [ -z "$MODE" ]; then
	# the parent starts another child when one dies
	[ $(echo $KIDS | wc -w) = 1 ]; ok $? "httpd has one child ($KIDS)"
	kill -9 $KIDS; for i in $(seq 40); do NEW=$(pgrep -P $WEB); [ -n "$NEW" ] && [ "$NEW" != "$KIDS" ] && break; sleep .5; done
	[ -n "$KIDS" ] && [ -n "$NEW" ] && [ "$NEW" != "$KIDS" ] && [ "$(get db.php)" = "$(cat $O/db2.txt)" ]; ok $? "a killed child is replaced ($NEW)"
	KIDS=$NEW
fi
kill $WEB $KIDS 2>/dev/null; sleep 1; db_down 2
say "done, $bad failed"

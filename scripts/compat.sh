#!/bin/bash
# Compatibility run over widely used images, through Docker's own CLI and dockless serve: each image is
# pulled, checked with a command that does real work, then removed again, so only one image is on
# disk at a time.
#
#   make compat                 all of them (a release build)
#   make compat IMAGES="redis php"  the ones whose name matches; scripts/compat.sh runs it directly
#
# The server is one of its own on a socket of its own, unless one already has the store (dockless service
# install's): then that one. Official images come from ECR Public's mirror of Docker Hub's library,
# which allows far more anonymous pulls than Docker Hub does.
set -u
cd "$(dirname "$0")/.."
DOCKLESS=${DOCKLESS:-$PWD/bin/dockless}
L=public.ecr.aws/docker/library
OUT=.test-data/compat.md
TIMEOUT=${TIMEOUT:-300}
mkdir -p .test-data
TMPD=$(mktemp -d)
sh scripts/fetch-docker-tools.sh .test-data/tools
export DOCKER_CONFIG=$PWD/.test-data/tools/config
"$DOCKLESS" serve --socket "$TMPD/d.sock" --idle 3600 2>"$TMPD/serve.log" &
SERVER=$!
disown $SERVER
trap 'kill $SERVER 2>/dev/null; rm -rf "$TMPD"' EXIT
for _ in $(seq 50); do [ -S "$TMPD/d.sock" ] && break; kill -0 $SERVER 2>/dev/null || break; sleep 0.1; done
if [ -S "$TMPD/d.sock" ]; then export DOCKER_HOST=unix://$TMPD/d.sock; else export DOCKER_HOST=unix://${DOCKLESS_HOME:-$HOME/.dockless}/docker.sock; fi
docker() { .test-data/tools/docker "$@"; }

# name | image | docker run options | check (run by sh in the container) | expected output (grep -E)
CASES=$(cat <<EOF
alpine|$L/alpine:3.22||cat /etc/alpine-release|^3\\.22
debian|$L/debian:bookworm-slim||cat /etc/debian_version|^12\\.
ubuntu|$L/ubuntu:24.04||. /etc/os-release; echo \$VERSION_ID|^24\\.04
busybox|$L/busybox:latest||busybox echo ok|^ok
postgres|$L/postgres:17-alpine|-e POSTGRES_PASSWORD=x -e PGPASSWORD=x|docker-entrypoint.sh postgres >/tmp/s.log 2>&1 & for i in \$(seq 90); do pg_isready -q -h 127.0.0.1 && break; sleep 1; done; psql -h 127.0.0.1 -U postgres -tAc 'select 40+2'|^42
redis|$L/redis:7-alpine||redis-server --daemonize yes >/dev/null; sleep 1; redis-cli set k 42 >/dev/null; redis-cli get k|^42
memcached|$L/memcached:alpine||memcached -u root -d; sleep 1; printf 'set k 0 0 2\\r\\n42\\r\\nget k\\r\\nquit\\r\\n' >/tmp/q; nc 127.0.0.1 11211 </tmp/q >/tmp/o; grep -A1 VALUE /tmp/o|^42
mariadb|$L/mariadb:11|-e MARIADB_ROOT_PASSWORD=x|docker-entrypoint.sh mariadbd >/tmp/s.log 2>&1 & for i in \$(seq 120); do mariadb -h127.0.0.1 -uroot -px -e 'select 1' >/dev/null 2>&1 && break; sleep 1; done; mariadb -h127.0.0.1 -uroot -px -Ne 'select 40+2'|^42
mysql|$L/mysql:8.4|-e MYSQL_ROOT_PASSWORD=x|docker-entrypoint.sh mysqld >/tmp/s.log 2>&1 & for i in \$(seq 180); do mysql -h127.0.0.1 -uroot -px -e 'select 1' >/dev/null 2>&1 && break; sleep 1; done; mysql -h127.0.0.1 -uroot -px -Ne 'select 40+2' 2>/dev/null|^42
nginx|$L/nginx:alpine||nginx; sleep 1; wget -qO- http://127.0.0.1/|Welcome to nginx
httpd|$L/httpd:alpine||httpd -k start; sleep 1; wget -qO- http://127.0.0.1/|It works
haproxy|$L/haproxy:alpine||haproxy -v|HAProxy version
caddy|$L/caddy:alpine||(caddy file-server --listen :8080 --root /usr/share/caddy >/dev/null 2>&1 &); sleep 3; wget -qO- http://127.0.0.1:8080/|Caddy
traefik|$L/traefik:latest||traefik version|^Version:
nats|$L/nats:alpine||nats-server --version|nats-server: v
python|$L/python:3-alpine||python3 -c 'import json, sqlite3, ssl, hashlib, threading; print(sum(range(10)) - 3)'|^42
ruby|$L/ruby:3-alpine||ruby -rjson -ropenssl -e 'puts JSON.dump(6 * 7)'|^42
php|$L/php:cli-alpine||php -r 'echo 6 * 7, PHP_EOL;'|^42
perl|$L/perl:slim||perl -e 'print 6 * 7, "\\n"'|^42
golang|$L/golang:alpine||cd /tmp && printf 'package main\\nimport "fmt"\\nfunc main() { fmt.Println(6 * 7) }\\n' > m.go && go run m.go|^42
node|$L/node:22-alpine||node -e 'console.log(6 * 7)'|^42
java|$L/eclipse-temurin:21-jre-alpine||java -version 2>&1|Runtime Environment
rabbitmq|$L/rabbitmq:4-alpine||erl -noshell -eval 'io:format("~p~n", [6 * 7]), halt().'|^42
mongo|$L/mongo:8||mongod --version|db version
wordpress|$L/wordpress:latest||docker-entrypoint.sh apache2-foreground >/tmp/s.log 2>&1 & for i in \$(seq 60); do curl -sL http://127.0.0.1/ >/tmp/o 2>/dev/null && break; sleep 1; done; cat /tmp/o|Setup Configuration File
grafana|grafana/grafana:latest|--entrypoint=|grafana server --homepath /usr/share/grafana >/tmp/s.log 2>&1 & for i in \$(seq 90); do wget -qO- http://127.0.0.1:3000/api/health 2>/dev/null && break; sleep 1; done|"database": *"ok"
prometheus|prom/prometheus:latest|--entrypoint=|prometheus --config.file=/etc/prometheus/prometheus.yml --storage.tsdb.path=/tmp/p >/tmp/s.log 2>&1 & for i in \$(seq 60); do wget -qO- http://127.0.0.1:9090/-/ready 2>/dev/null && break; sleep 1; done|Ready
registry|$L/registry:3|--entrypoint=|registry serve /etc/distribution/config.yml >/tmp/s.log 2>&1 & for i in \$(seq 30); do wget -qO- http://127.0.0.1:5000/v2/ 2>/dev/null && break; sleep 1; done|^\\{\\}
influxdb|$L/influxdb:2-alpine||influxd >/tmp/s.log 2>&1 & for i in \$(seq 60); do wget -qO- http://127.0.0.1:8086/health 2>/dev/null && break; sleep 1; done|"pass"
mosquitto|$L/eclipse-mosquitto:2||mosquitto -d; for i in \$(seq 30); do mosquitto_pub -h 127.0.0.1 -t t -r -m 42 2>/dev/null && break; sleep 1; done; mosquitto_sub -h 127.0.0.1 -C 1 -W 10 -t t|^42
rust|$L/rust:alpine||cd /tmp && cargo new -q h && cd h && cargo run -q|Hello, world
tomcat|$L/tomcat:jre21||catalina.sh start >/dev/null 2>&1; for i in \$(seq 90); do curl -s http://127.0.0.1:8080/ >/tmp/o 2>/dev/null && break; sleep 1; done; cat /tmp/o|Apache Tomcat
kafka|apache/kafka:latest||/etc/kafka/docker/run >/tmp/s.log 2>&1 & for i in \$(seq 90); do /opt/kafka/bin/kafka-topics.sh --bootstrap-server 127.0.0.1:9092 --create --topic t >/dev/null 2>&1 && break; sleep 1; done; /opt/kafka/bin/kafka-topics.sh --bootstrap-server 127.0.0.1:9092 --list|^t\$
EOF
)

pass=0 fail=0
printf '| image | result | pull | check | note |\n| --- | --- | --- | --- | --- |\n' > "$OUT"
while IFS='|' read -r name image opts check expect; do
  [ -z "$name" ] && continue
  if [ $# -gt 0 ]; then hit=0; for w in "$@"; do [[ $name == *$w* ]] && hit=1; done; [ $hit = 1 ] || continue; fi
  t0=$(date +%s)
  if ! docker pull -q "$image" > $TMPD/pull.log 2>&1; then
    fail=$((fail + 1)); echo "FAIL $name (pull)"
    printf '| %s | fail | - | - | pull: %s |\n' "$name" "$(tail -1 $TMPD/pull.log | tr '|' '/')" >> "$OUT"
    continue
  fi
  t1=$(date +%s)
  # shellcheck disable=SC2086
  got=$(timeout "$TIMEOUT" .test-data/tools/docker run --rm --name "compat-$name" $opts "$image" sh -c "$check" 2>$TMPD/err.log)
  t2=$(date +%s)
  if echo "$got" | grep -qE "$expect"; then
    pass=$((pass + 1)); res=pass; note=""; echo "ok   $name"
  else
    fail=$((fail + 1)); res=fail
    note=$(grep -E "fatal|host signal|cannot execute|rror" $TMPD/err.log | head -1 | cut -c1-90 | tr '|' '/')
    [ -z "$note" ] && note="got: $(echo "$got" | head -1 | cut -c1-60 | tr '|' '/')"
    echo "FAIL $name: $note"
  fi
  printf '| %s | %s | %ss | %ss | %s |\n' "$name" "$res" $((t1 - t0)) $((t2 - t1)) "$note" >> "$OUT"
  docker rm -f "compat-$name" >/dev/null 2>&1  # (a timed-out run's)
  docker rmi "$image" >/dev/null 2>&1
done <<< "$CASES"
echo "$pass passed, $fail failed (table in $OUT)"

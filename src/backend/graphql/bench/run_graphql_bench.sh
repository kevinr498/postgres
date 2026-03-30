#!/usr/bin/env bash
set -euo pipefail

PGHOST="${PGHOST:-127.0.0.1}"
PGPORT="${PGPORT:-55434}"
PGDATABASE="${PGDATABASE:-postgres}"
PGUSER="${PGUSER:-postgres}"
GRAPHQL_URL="${GRAPHQL_URL:-http://127.0.0.1:8084/postgres/graphql}"
CONCURRENCY="${CONCURRENCY:-16}"
REQUESTS="${REQUESTS:-200}"
CURL_MAX_TIME="${CURL_MAX_TIME:-10}"

small_query='{"query":"query BenchSmall { users { id name } }"}'
medium_query='{"query":"query BenchMedium { users { id name posts_collection { id title } } }"}'
large_query='{"query":"query BenchLarge { users { id name posts_collection { id title comments_collection { id body } } } }"}'

setup_fixture() {
  psql "postgresql://${PGUSER}@${PGHOST}:${PGPORT}/${PGDATABASE}?sslmode=disable" <<'SQL'
create table if not exists public.users (
  id int primary key,
  name text not null
);
create table if not exists public.posts (
  id int primary key,
  title text not null,
  user_id int not null references public.users(id)
);
create table if not exists public.comments (
  id int primary key,
  body text not null,
  post_id int not null references public.posts(id)
);

truncate table public.comments, public.posts, public.users;

insert into public.users(id, name)
select g, 'user-' || g
from generate_series(1, 100) g;

insert into public.posts(id, title, user_id)
select (u * 1000) + p,
       'post-' || u || '-' || p,
       u
from generate_series(1, 100) u,
     generate_series(1, 10) p;

insert into public.comments(id, body, post_id)
select (p.id * 100) + c,
       'comment-' || p.id || '-' || c,
       p.id
from public.posts p,
     generate_series(1, 5) c;
SQL
}

run_case() {
  local label="$1"
  local payload="$2"
  local tmpfile
  local start_ns
  local end_ns
  local elapsed_ns
  local elapsed_s
  local qps
  local ok_count
  local err_count

  tmpfile="$(mktemp)"
  export GRAPHQL_URL

  printf '%s\n' "Benchmarking ${label}: requests=${REQUESTS} concurrency=${CONCURRENCY}"
  start_ns="$(python3 - <<'PY'
import time
print(time.time_ns())
PY
)"
  seq "${REQUESTS}" | xargs -I{} -P "${CONCURRENCY}" \
    sh -c '
      if curl -sS --max-time "${0}" -o /dev/null -H "content-type: application/json" \
        -X POST "${1}" --data "${2}"; then
        echo ok
      else
        echo err
      fi
    ' "${CURL_MAX_TIME}" "${GRAPHQL_URL}" "${payload}" >>"${tmpfile}"
  end_ns="$(python3 - <<'PY'
import time
print(time.time_ns())
PY
)"
  elapsed_ns=$((end_ns - start_ns))
  elapsed_s="$(python3 - <<PY
elapsed_ns = ${elapsed_ns}
requests = ${REQUESTS}
elapsed_s = elapsed_ns / 1_000_000_000
qps = requests / elapsed_s if elapsed_s > 0 else 0
print(f"{elapsed_s:.3f} {qps:.2f}")
PY
)"
  ok_count="$(grep -c '^ok$' "${tmpfile}" || true)"
  err_count="$(grep -c '^err$' "${tmpfile}" || true)"
  printf '%s\n' "  elapsed_s qps: ${elapsed_s}"
  printf '%s\n' "  ok err: ${ok_count} ${err_count}"
  rm -f "${tmpfile}"
}

setup_fixture
run_case "small" "${small_query}"
run_case "medium" "${medium_query}"
run_case "large" "${large_query}"

#!/usr/bin/env bash
set -euo pipefail

PGHOST="${PGHOST:-127.0.0.1}"
PGPORT="${PGPORT:-55434}"
PGDATABASE="${PGDATABASE:-postgres}"
PGUSER="${PGUSER:-postgres}"
GRAPHQL_URL="${GRAPHQL_URL:-http://127.0.0.1:8084/postgres/graphql}"
CONCURRENCY="${CONCURRENCY:-16}"
REQUESTS="${REQUESTS:-200}"

small_query='{"query":"query { users { id name } }"}'
medium_query='{"query":"query { users { id name posts_collection { id title } } }"}'
large_query='{"query":"query { users { id name posts_collection { id title comments_collection { id body } } } }"}'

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

  tmpfile="$(mktemp)"
  export GRAPHQL_URL

  printf '%s\n' "Benchmarking ${label}: requests=${REQUESTS} concurrency=${CONCURRENCY}"
  time seq "${REQUESTS}" | xargs -I{} -P "${CONCURRENCY}" \
    curl -sS -o /dev/null -H 'content-type: application/json' \
    -X POST "${GRAPHQL_URL}" --data "${payload}" >>"${tmpfile}"
  rm -f "${tmpfile}"
}

setup_fixture
run_case "small" "${small_query}"
run_case "medium" "${medium_query}"
run_case "large" "${large_query}"

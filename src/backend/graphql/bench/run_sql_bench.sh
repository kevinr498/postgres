#!/usr/bin/env bash
set -euo pipefail

PGHOST="${PGHOST:-127.0.0.1}"
PGPORT="${PGPORT:-55434}"
PGDATABASE="${PGDATABASE:-postgres}"
PGUSER="${PGUSER:-postgres}"
CONCURRENCY="${CONCURRENCY:-16}"
TRANSACTIONS="${TRANSACTIONS:-200}"
PGBENCH_BIN="${PGBENCH_BIN:-$(command -v pgbench)}"

if [[ -z "${PGBENCH_BIN}" ]]; then
  echo "pgbench not found" >&2
  exit 1
fi

DB_URL="postgresql://${PGUSER}@${PGHOST}:${PGPORT}/${PGDATABASE}?sslmode=disable"

setup_fixture() {
  psql "${DB_URL}" <<'SQL'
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

create_sql_scripts() {
  local dir="$1"

  cat >"${dir}/small.sql" <<'SQL'
SELECT u.id, u.name
FROM public.users u
ORDER BY u.id;
SQL

  cat >"${dir}/medium.sql" <<'SQL'
SELECT u.id,
       u.name,
       p.id AS post_id,
       p.title
FROM public.users u
LEFT JOIN public.posts p
  ON p.user_id = u.id
ORDER BY u.id, p.id;
SQL

  cat >"${dir}/large.sql" <<'SQL'
SELECT u.id,
       u.name,
       p.id AS post_id,
       p.title,
       c.id AS comment_id,
       c.body
FROM public.users u
LEFT JOIN public.posts p
  ON p.user_id = u.id
LEFT JOIN public.comments c
  ON c.post_id = p.id
ORDER BY u.id, p.id, c.id;
SQL
}

run_case() {
  local label="$1"
  local sql_file="$2"
  local output

  echo "Benchmarking ${label}: transactions=${TRANSACTIONS} concurrency=${CONCURRENCY}"
  output="$("${PGBENCH_BIN}" \
    --no-vacuum \
    --protocol=prepared \
    --client="${CONCURRENCY}" \
    --transactions="${TRANSACTIONS}" \
    --file="${sql_file}" \
    "${DB_URL}")"
  printf '%s\n' "${output}" | sed 's/^/  /'
}

main() {
  local tmpdir

  tmpdir="$(mktemp -d)"
  trap "rm -rf '${tmpdir}'" EXIT

  setup_fixture
  create_sql_scripts "${tmpdir}"
  run_case "small" "${tmpdir}/small.sql"
  run_case "medium" "${tmpdir}/medium.sql"
  run_case "large" "${tmpdir}/large.sql"
}

main "$@"

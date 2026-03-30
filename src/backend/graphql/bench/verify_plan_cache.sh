#!/usr/bin/env bash
set -euo pipefail

PGHOST="${PGHOST:-127.0.0.1}"
PGPORT="${PGPORT:-55434}"
PGDATABASE="${PGDATABASE:-postgres}"
PGUSER="${PGUSER:-postgres}"
GRAPHQL_URL="${GRAPHQL_URL:-http://127.0.0.1:8084/postgres/graphql}"

psql_cmd() {
  psql "postgresql://${PGUSER}@${PGHOST}:${PGPORT}/${PGDATABASE}?sslmode=disable" "$@"
}

graphql() {
  local payload="$1"
  curl -sS -H 'content-type: application/json' \
    -X POST "${GRAPHQL_URL}" \
    --data "${payload}"
}

require_jq() {
  if ! command -v jq >/dev/null 2>&1; then
    echo "jq is required for verify_plan_cache.sh" >&2
    exit 1
  fi
}

seed_fixture() {
  psql_cmd <<'SQL'
set client_min_messages = warning;

drop table if exists public.plan_cache_comments;
drop table if exists public.plan_cache_posts;
drop table if exists public.plan_cache_users;

create table public.plan_cache_users (
  id int primary key,
  tenant_id text not null,
  name text not null
);

create table public.plan_cache_posts (
  id int primary key,
  user_id int not null references public.plan_cache_users(id),
  title text not null
);

create table public.plan_cache_comments (
  id int primary key,
  post_id int not null references public.plan_cache_posts(id),
  body text not null
);

insert into public.plan_cache_users(id, tenant_id, name) values
  (1, 'tenant-a', 'Alice'),
  (2, 'tenant-b', 'Bob');

insert into public.plan_cache_posts(id, user_id, title) values
  (10, 1, 'Alice Post'),
  (11, 1, 'Alice Post 2'),
  (20, 2, 'Bob Post');

insert into public.plan_cache_comments(id, post_id, body) values
  (100, 10, 'Alice Comment'),
  (101, 11, 'Alice Comment 2'),
  (200, 20, 'Bob Comment');

do $$
begin
  if not exists (
    select 1
    from pg_roles
    where rolname = 'graphql_role_a'
  ) then
    create role graphql_role_a login;
  end if;
  if not exists (
    select 1
    from pg_roles
    where rolname = 'graphql_role_b'
  ) then
    create role graphql_role_b login;
  end if;
end
$$;

grant usage on schema public to graphql_role_a, graphql_role_b;
grant select on public.plan_cache_users,
               public.plan_cache_posts,
               public.plan_cache_comments
to graphql_role_a, graphql_role_b;
SQL
}

write_policy_file() {
  local datadir
  datadir="$(psql_cmd -At -c "show data_directory;")"
  cat >"${datadir}/graphql.policies" <<'POLICY'
role graphql_role_a
table public.plan_cache_users select
table public.plan_cache_posts select
table public.plan_cache_comments select
row public.plan_cache_users tenant_id = 'tenant-a'

role graphql_role_b
table public.plan_cache_users select
table public.plan_cache_posts select
table public.plan_cache_comments select
row public.plan_cache_users tenant_id = 'tenant-b'
POLICY
}

expect_json() {
  local label="$1"
  local payload="$2"
  local jq_expr="$3"
  local expected="$4"
  local actual

  actual="$(graphql "${payload}" | jq -c "${jq_expr}")"
  if [[ "${actual}" != "${expected}" ]]; then
    echo "FAIL ${label}" >&2
    echo "  expected: ${expected}" >&2
    echo "  actual:   ${actual}" >&2
    exit 1
  fi
  echo "ok ${label}"
}

verify_same_shape_different_values() {
  local payload_one
  local payload_two

  payload_one='{"query":"query FetchUser($id: Int!) { plan_cache_users(where: { id: { _eq: $id } }) { id name } }","operationName":"FetchUser","variables":{"id":1}}'
  payload_two='{"query":"query FetchUser($id: Int!) { plan_cache_users(where: { id: { _eq: $id } }) { id name } }","operationName":"FetchUser","variables":{"id":2}}'

  expect_json "same shape different variable values (1)" "${payload_one}" \
    '.data.plan_cache_users | map(.id)' '[1]'
  expect_json "same shape different variable values (2)" "${payload_two}" \
    '.data.plan_cache_users | map(.id)' '[2]'
}

verify_same_shape_different_pagination_values() {
  local payload_one
  local payload_two

  payload_one='{"query":"query FetchUsers($limit: Int!, $offset: Int!) { plan_cache_users(order_by:[{id:DESC}], limit:$limit, offset:$offset) { id name } }","operationName":"FetchUsers","variables":{"limit":1,"offset":0}}'
  payload_two='{"query":"query FetchUsers($limit: Int!, $offset: Int!) { plan_cache_users(order_by:[{id:DESC}], limit:$limit, offset:$offset) { id name } }","operationName":"FetchUsers","variables":{"limit":1,"offset":1}}'

  expect_json "same shape different pagination values (page 1)" "${payload_one}" \
    '.data.plan_cache_users | map(.id)' '[2]'
  expect_json "same shape different pagination values (page 2)" "${payload_two}" \
    '.data.plan_cache_users | map(.id)' '[1]'
}

verify_same_shape_different_roles() {
  local payload='{"query":"query { plan_cache_users { id name } }"}'
  local actual_a
  local actual_b

  actual_a="$(curl -sS -H 'content-type: application/json' -H 'X-GraphQL-Role: graphql_role_a' \
    -X POST "${GRAPHQL_URL}" --data "${payload}" | jq -c '.data.plan_cache_users | map(.id)')"
  actual_b="$(curl -sS -H 'content-type: application/json' -H 'X-GraphQL-Role: graphql_role_b' \
    -X POST "${GRAPHQL_URL}" --data "${payload}" | jq -c '.data.plan_cache_users | map(.id)')"

  [[ "${actual_a}" == '[1]' ]] || { echo "FAIL same shape different roles (role a): ${actual_a}" >&2; exit 1; }
  [[ "${actual_b}" == '[2]' ]] || { echo "FAIL same shape different roles (role b): ${actual_b}" >&2; exit 1; }
  echo "ok same shape different roles"
}

verify_schema_invalidation_after_ddl() {
  local before
  local after

  before="$(graphql '{"query":"query { plan_cache_users { id name } }"}' | jq -c '.data.plan_cache_users[0] | has("nickname")')"
  [[ "${before}" == 'false' ]] || { echo "FAIL schema invalidation precondition: ${before}" >&2; exit 1; }

  psql_cmd -c "alter table public.plan_cache_users add column nickname text;"

  after="$(graphql '{"query":"query { plan_cache_users { id name nickname } }"}' | jq -c '.data.plan_cache_users | map(has("nickname")) | all')"
  [[ "${after}" == 'true' ]] || { echo "FAIL schema invalidation after ddl: ${after}" >&2; exit 1; }
  echo "ok schema invalidation after ddl"
}

verify_relationship_queries_with_reused_plans() {
  local payload

  payload='{"query":"query FetchUsers($id: Int!) { plan_cache_users(where: { id: { _eq: $id } }) { id name plan_cache_posts_collection { id title plan_cache_comments_collection { id body } } } }","operationName":"FetchUsers","variables":{"id":1}}'
  expect_json "relationship query returning nested graph" "${payload}" \
    '.data.plan_cache_users[0].plan_cache_posts_collection | map(.id)' '[10,11]'
}

verify_ordered_queries_with_reused_plans() {
  local payload='{"query":"query OrderedUsers($limit: Int!, $offset: Int!) { plan_cache_users(order_by:[{id:DESC}], limit:$limit, offset:$offset) { id name } }","operationName":"OrderedUsers","variables":{"limit":2,"offset":0}}'

  expect_json "ordered query with reused plan" "${payload}" \
    '.data.plan_cache_users | map(.id)' '[2,1]'
}

verify_aggregate_queries_with_reused_plans() {
  local payload='{"query":"query CountUsers($tenant: String!) { plan_cache_users_aggregate(where: { tenant_id: { _eq: $tenant } }) { count } }","operationName":"CountUsers","variables":{"tenant":"tenant-a"}}'

  expect_json "aggregate query with reused plan" "${payload}" \
    '.data.plan_cache_users_aggregate.count' '1'
}

verify_row_filtered_queries_with_reused_plans() {
  local payload='{"query":"query FetchUsers($id: Int!) { plan_cache_users(where: { id: { _eq: $id } }) { id tenant_id name } }","operationName":"FetchUsers","variables":{"id":2}}'
  local actual

  actual="$(curl -sS -H 'content-type: application/json' -H 'X-GraphQL-Role: graphql_role_a' \
    -X POST "${GRAPHQL_URL}" --data "${payload}" | jq -c '.data.plan_cache_users')"
  [[ "${actual}" == '[]' ]] || { echo "FAIL row-filtered reused plan: ${actual}" >&2; exit 1; }
  echo "ok row-filtered queries with reused plans"
}

verify_role_filtered_aggregate_with_reused_plans() {
  local payload='{"query":"query { plan_cache_users_aggregate { count } }"}'
  local actual_a
  local actual_b

  actual_a="$(curl -sS -H 'content-type: application/json' -H 'X-GraphQL-Role: graphql_role_a' \
    -X POST "${GRAPHQL_URL}" --data "${payload}" | jq -c '.data.plan_cache_users_aggregate.count')"
  actual_b="$(curl -sS -H 'content-type: application/json' -H 'X-GraphQL-Role: graphql_role_b' \
    -X POST "${GRAPHQL_URL}" --data "${payload}" | jq -c '.data.plan_cache_users_aggregate.count')"

  [[ "${actual_a}" == '1' ]] || { echo "FAIL role-filtered aggregate (role a): ${actual_a}" >&2; exit 1; }
  [[ "${actual_b}" == '1' ]] || { echo "FAIL role-filtered aggregate (role b): ${actual_b}" >&2; exit 1; }
  echo "ok role-filtered aggregate with reused plans"
}

main() {
  require_jq
  seed_fixture
  write_policy_file
  verify_same_shape_different_values
  verify_same_shape_different_pagination_values
  verify_same_shape_different_roles
  verify_schema_invalidation_after_ddl
  verify_relationship_queries_with_reused_plans
  verify_ordered_queries_with_reused_plans
  verify_aggregate_queries_with_reused_plans
  verify_row_filtered_queries_with_reused_plans
  verify_role_filtered_aggregate_with_reused_plans
  echo "all GraphQL plan-cache verification checks passed"
}

main "$@"

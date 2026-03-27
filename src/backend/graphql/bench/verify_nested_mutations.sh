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
    echo "jq is required for verify_nested_mutations.sh" >&2
    exit 1
  fi
}

seed_fixture() {
  psql_cmd <<'SQL'
set client_min_messages = warning;

drop table if exists public.verify_comments;
drop table if exists public.verify_posts;
drop table if exists public.verify_users;

create table public.verify_users (
  id int primary key,
  name text not null
);

create table public.verify_posts (
  id int primary key,
  user_id int not null references public.verify_users(id),
  title text not null
);

create table public.verify_comments (
  id int primary key,
  post_id int not null references public.verify_posts(id),
  body text not null
);

insert into public.verify_users(id, name) values (1, 'alice');
insert into public.verify_posts(id, user_id, title) values
  (10, 1, 'first'),
  (11, 1, 'second');
insert into public.verify_comments(id, post_id, body) values
  (100, 10, 'alpha'),
  (101, 11, 'beta');
SQL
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

expect_json_response() {
  local label="$1"
  local response="$2"
  local jq_expr="$3"
  local expected="$4"
  local actual

  actual="$(printf '%s' "${response}" | jq -c "${jq_expr}")"
  if [[ "${actual}" != "${expected}" ]]; then
    echo "FAIL ${label}" >&2
    echo "  expected: ${expected}" >&2
    echo "  actual:   ${actual}" >&2
    exit 1
  fi
  echo "ok ${label}"
}

verify_nested_insert() {
  local payload
  local response

  payload='{"query":"mutation { insert_verify_users(objects: [{ id: 2, name: \"bob\", verify_posts_collection: { insert: [{ id: 20, title: \"post-20\", verify_comments_collection: { insert: [{ id: 200, body: \"comment-200\" }] } }] } }]) { affected_rows returning { id name verify_posts_collection { id title verify_comments_collection { id body } } } } }"}'
  response="$(graphql "${payload}")"

  expect_json_response "nested insert affected rows" "${response}" \
    '.data.insert_verify_users.affected_rows' '1'
  expect_json_response "nested insert children visible" "${response}" \
    '.data.insert_verify_users.returning[0].verify_posts_collection[0].verify_comments_collection[0].id' '200'
}

verify_nested_only_parent_update() {
  local payload
  local response

  payload='{"query":"mutation { update_verify_users(where: { id: { _eq: 1 } }, set: { verify_posts_collection: { update: { where: { id: { _eq: 10 } }, set: { title: \"updated-first\" } } } }) { affected_rows returning { id name verify_posts_collection { id title } } } }"}'
  response="$(graphql "${payload}")"

  expect_json_response "nested-only update affected rows" "${response}" \
    '.data.update_verify_users.affected_rows' '1'
  expect_json_response "nested-only update returning refreshed children" "${response}" \
    '.data.update_verify_users.returning[0].verify_posts_collection | map(select(.id == 10))[0].title' '"updated-first"'
}

verify_mixed_parent_child_update() {
  local payload
  local response

  payload='{"query":"mutation { update_verify_users(where: { id: { _eq: 1 } }, set: { name: \"alice-renamed\", verify_posts_collection: { update: { where: { id: { _eq: 11 } }, set: { title: \"updated-second\" } } } }) { affected_rows returning { id name verify_posts_collection { id title } } } }"}'
  response="$(graphql "${payload}")"

  expect_json_response "mixed update parent name" "${response}" \
    '.data.update_verify_users.returning[0].name' '"alice-renamed"'
  expect_json_response "mixed update child title" "${response}" \
    '.data.update_verify_users.returning[0].verify_posts_collection | map(select(.id == 11))[0].title' '"updated-second"'
}

verify_nested_delete() {
  local payload
  local response

  payload='{"query":"mutation { update_verify_users(where: { id: { _eq: 1 } }, set: { verify_posts_collection: { delete: { where: { id: { _eq: 11 } } } } }) { affected_rows returning { id verify_posts_collection { id title } } } }"}'
  response="$(graphql "${payload}")"

  expect_json_response "nested delete affected rows" "${response}" \
    '.data.update_verify_users.affected_rows' '1'
  expect_json_response "nested delete prunes child" "${response}" \
    '.data.update_verify_users.returning[0].verify_posts_collection | map(.id)' '[10]'
}

verify_subscription_parse_and_introspection() {
  expect_json "subscription executes current snapshot" \
    '{"query":"subscription WatchUsers { verify_users { id name } }","operationName":"WatchUsers"}' \
    '.data.verify_users | map(.id)' '[1,2]'

  expect_json "schema exposes subscription type" \
    '{"query":"{ __schema { queryType { name } mutationType { name } subscriptionType { name } directives { name } } }"}' \
    '.data.__schema.subscriptionType.name' '"Subscription"'

  expect_json "mutation root introspection exists" \
    '{"query":"{ __type(name: \"Mutation\") { name fields { name } } }"}' \
    '.data.__type.fields | map(.name) | any(. == "update_verify_users")' 'true'
}

main() {
  require_jq
  seed_fixture
  verify_nested_insert
  verify_nested_only_parent_update
  verify_mixed_parent_child_update
  verify_nested_delete
  verify_subscription_parse_and_introspection
  echo "all nested mutation and introspection verification checks passed"
}

main "$@"

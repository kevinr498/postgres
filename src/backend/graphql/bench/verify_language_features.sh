#!/usr/bin/env bash
set -euo pipefail

PGHOST="${PGHOST:-127.0.0.1}"
PGPORT="${PGPORT:-55484}"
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
    echo "jq is required for verify_language_features.sh" >&2
    exit 1
  fi
}

seed_fixture() {
  psql_cmd <<'SQL'
set client_min_messages = warning;

drop table if exists public.language_users;

create table public.language_users (
  id int primary key,
  name text not null
);

insert into public.language_users(id, name) values
  (1, 'Alice'),
  (2, 'Bob');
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

verify_named_fragment() {
  local payload='{"query":"query FetchUsers { ...UsersRoot } fragment UsersRoot on Query { language_users { ...UserFields } } fragment UserFields on language_users { id name }","operationName":"FetchUsers"}'

  expect_json "named fragments" "${payload}" \
    '.data.language_users | map(.id)' '[1,2]'
}

verify_inline_fragment() {
  local payload='{"query":"query { language_users { ... on language_users { id name } } }"}'

  expect_json "inline fragments" "${payload}" \
    '.data.language_users | map(.name)' '["Alice","Bob"]'
}

verify_directives() {
  local payload='{"query":"query { language_users { id name @skip(if: true) alias_name: name @include(if: true) } }"}'

  expect_json "field directives" "${payload}" \
    '.data.language_users[0] | has("name")' 'false'
  expect_json "field directives include" "${payload}" \
    '.data.language_users[0].alias_name' '"Alice"'
}

verify_fragment_directives() {
  local payload='{"query":"query { language_users { id ...NameFragment @include(if: true) ...Skipped @skip(if: true) } } fragment NameFragment on language_users { name } fragment Skipped on language_users { skipped_name: name }"}'

  expect_json "fragment directives include" "${payload}" \
    '.data.language_users[0].name' '"Alice"'
  expect_json "fragment directives skip" "${payload}" \
    '.data.language_users[0] | has("skipped_name")' 'false'
}

verify_variable_coercion() {
  local payload='{"query":"query FetchUsers($limit: Int!, $offset: Int!) { language_users(order_by:[{id:DESC}], limit:$limit, offset:$offset) { id name } }","operationName":"FetchUsers","variables":{"limit":"1","offset":0.0}}'

  expect_json "variable coercion" "${payload}" \
    '.data.language_users | map(.id)' '[2]'
}

main() {
  require_jq
  seed_fixture
  verify_named_fragment
  verify_inline_fragment
  verify_directives
  verify_fragment_directives
  verify_variable_coercion
  echo "all GraphQL language feature verification checks passed"
}

main "$@"

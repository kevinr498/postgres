#!/usr/bin/env bash
set -euo pipefail

PGHOST="${PGHOST:-127.0.0.1}"
PGPORT="${PGPORT:-55484}"
PGDATABASE="${PGDATABASE:-postgres}"
PGUSER="${PGUSER:-postgres}"
GRAPHQL_URL="${GRAPHQL_URL:-http://127.0.0.1:8084/postgres/graphql}"
JWT_SECRET="${JWT_SECRET:-graphql-dev-secret}"
JWT_ISSUER="${JWT_ISSUER:-graphql-dev}"
JWT_AUDIENCE="${JWT_AUDIENCE:-graphql-api}"
JWT_CLAIMS_PREFIX="${JWT_CLAIMS_PREFIX:-jwt.claim}"

psql_cmd() {
  psql "postgresql://${PGUSER}@${PGHOST}:${PGPORT}/${PGDATABASE}?sslmode=disable" "$@"
}

require_tools() {
  local tool

  for tool in jq openssl curl; do
    if ! command -v "${tool}" >/dev/null 2>&1; then
      echo "${tool} is required for verify_jwt_auth.sh" >&2
      exit 1
    fi
  done
}

base64url() {
  openssl base64 -A | tr '+/' '-_' | tr -d '='
}

jwt_sign() {
  local payload_json="$1"
  local header_json='{"alg":"HS256","typ":"JWT"}'
  local header_b64
  local payload_b64
  local signing_input
  local signature_b64

  header_b64="$(printf '%s' "${header_json}" | base64url)"
  payload_b64="$(printf '%s' "${payload_json}" | base64url)"
  signing_input="${header_b64}.${payload_b64}"
  signature_b64="$(printf '%s' "${signing_input}" | openssl dgst -binary -sha256 -hmac "${JWT_SECRET}" | base64url)"
  printf '%s.%s\n' "${signing_input}" "${signature_b64}"
}

graphql_with_status() {
  local payload="$1"
  shift || true

  curl -sS \
    -H 'content-type: application/json' \
    "$@" \
    -X POST "${GRAPHQL_URL}" \
    --data "${payload}" \
    -w $'\n%{http_code}'
}

expect_http_json() {
  local label="$1"
  local response_with_status="$2"
  local expected_status="$3"
  local jq_expr="$4"
  local expected_json="$5"
  local status
  local body
  local actual

  status="$(printf '%s' "${response_with_status}" | tail -n 1)"
  body="$(printf '%s' "${response_with_status}" | sed '$d')"
  if [[ "${status}" != "${expected_status}" ]]; then
    echo "FAIL ${label} status" >&2
    echo "  expected: ${expected_status}" >&2
    echo "  actual:   ${status}" >&2
    echo "  body:     ${body}" >&2
    exit 1
  fi
  actual="$(printf '%s' "${body}" | jq -c "${jq_expr}")"
  if [[ "${actual}" != "${expected_json}" ]]; then
    echo "FAIL ${label} body" >&2
    echo "  expected: ${expected_json}" >&2
    echo "  actual:   ${actual}" >&2
    echo "  body:     ${body}" >&2
    exit 1
  fi
  echo "ok ${label}"
}

seed_fixture() {
  psql_cmd <<'SQL'
set client_min_messages = warning;

drop table if exists public.jwt_accounts;
revoke all on schema public from jwt_role_a;
revoke all on schema public from jwt_role_b;
drop role if exists jwt_role_a;
drop role if exists jwt_role_b;

create role jwt_role_a login;
create role jwt_role_b login;

create table public.jwt_accounts (
  id int primary key,
  tenant_id text not null,
  owner text not null
);

insert into public.jwt_accounts(id, tenant_id, owner) values
  (1, 'tenant-a', 'alice'),
  (2, 'tenant-b', 'bob');

grant usage on schema public to jwt_role_a, jwt_role_b;
grant select on public.jwt_accounts to jwt_role_a, jwt_role_b;
SQL
}

write_policy_file() {
  local data_dir="${1}"

  cat > "${data_dir}/graphql.policies" <<EOF
role jwt_role_a
table public.jwt_accounts select
column public.jwt_accounts.id select
column public.jwt_accounts.tenant_id select
column public.jwt_accounts.owner select
row public.jwt_accounts tenant_id = current_setting('${JWT_CLAIMS_PREFIX}.tenant_id')

role jwt_role_b
table public.jwt_accounts select
column public.jwt_accounts.id select
column public.jwt_accounts.tenant_id select
column public.jwt_accounts.owner select
row public.jwt_accounts tenant_id = current_setting('${JWT_CLAIMS_PREFIX}.tenant_id')
EOF
}

verify_missing_token_rejected() {
  local response

  response="$(graphql_with_status '{"query":"query { jwt_accounts { id } }"}')"
  expect_http_json "missing token rejected" "${response}" "401" '.errors[0].message' '"missing Bearer token"'
}

verify_bad_signature_rejected() {
  local token
  local response

  token="$(jwt_sign "{\"iss\":\"${JWT_ISSUER}\",\"aud\":\"${JWT_AUDIENCE}\",\"role\":\"jwt_role_a\",\"tenant_id\":\"tenant-a\"}")"
  token="${token%?}x"
  response="$(graphql_with_status '{"query":"query { jwt_accounts { id } }"}' -H "Authorization: Bearer ${token}")"
  expect_http_json "bad signature rejected" "${response}" "401" '.errors[0].message' '"JWT signature verification failed"'
}

verify_role_claim_and_filter() {
  local token
  local response

  token="$(jwt_sign "{\"iss\":\"${JWT_ISSUER}\",\"aud\":\"${JWT_AUDIENCE}\",\"role\":\"jwt_role_a\",\"tenant_id\":\"tenant-a\"}")"
  response="$(graphql_with_status '{"query":"query { jwt_accounts { id tenant_id owner } }"}' -H "Authorization: Bearer ${token}")"
  expect_http_json "role claim row filter" "${response}" "200" '.data.jwt_accounts | map(.id)' '[1]'
}

verify_second_role_claim_and_filter() {
  local token
  local response

  token="$(jwt_sign "{\"iss\":\"${JWT_ISSUER}\",\"aud\":\"${JWT_AUDIENCE}\",\"role\":\"jwt_role_b\",\"tenant_id\":\"tenant-b\"}")"
  response="$(graphql_with_status '{"query":"query { jwt_accounts { id tenant_id owner } }"}' -H "Authorization: Bearer ${token}")"
  expect_http_json "second role claim row filter" "${response}" "200" '.data.jwt_accounts | map(.id)' '[2]'
}

verify_role_mismatch_rejected() {
  local token
  local response

  token="$(jwt_sign "{\"iss\":\"${JWT_ISSUER}\",\"aud\":\"${JWT_AUDIENCE}\",\"role\":\"jwt_role_a\",\"tenant_id\":\"tenant-a\"}")"
  response="$(graphql_with_status '{"query":"query { jwt_accounts { id } }"}' -H "Authorization: Bearer ${token}" -H 'X-GraphQL-Role: jwt_role_b')"
  expect_http_json "role mismatch rejected" "${response}" "403" '.errors[0].message' '"requested role does not match verified JWT role claim"'
}

main() {
  local data_dir

  require_tools
  data_dir="${1:-}"
  if [[ -z "${data_dir}" ]]; then
    echo "usage: verify_jwt_auth.sh <data-dir>" >&2
    exit 1
  fi

  seed_fixture
  write_policy_file "${data_dir}"
  verify_missing_token_rejected
  verify_bad_signature_rejected
  verify_role_claim_and_filter
  verify_second_role_claim_and_filter
  verify_role_mismatch_rejected
  echo "all JWT auth verification checks passed"
}

main "$@"

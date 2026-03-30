#!/usr/bin/env bash
set -euo pipefail

GRAPHQL_URL="${GRAPHQL_URL:-http://127.0.0.1:8084/postgres/graphql}"
JWT_SECRET="${JWT_SECRET:-dev-secret}"
JWT_ISSUER="${JWT_ISSUER:-graphql-soak}"
JWT_AUDIENCE="${JWT_AUDIENCE:-graphql-clients}"
REQUESTS_PER_WORKER="${REQUESTS_PER_WORKER:-250}"
WORKERS_PER_ROLE="${WORKERS_PER_ROLE:-4}"

if ! command -v python3 >/dev/null 2>&1; then
  echo "python3 is required for soak_jwt_permissions.sh" >&2
  exit 1
fi

GRAPHQL_URL="$GRAPHQL_URL" \
JWT_SECRET="$JWT_SECRET" \
JWT_ISSUER="$JWT_ISSUER" \
JWT_AUDIENCE="$JWT_AUDIENCE" \
REQUESTS_PER_WORKER="$REQUESTS_PER_WORKER" \
WORKERS_PER_ROLE="$WORKERS_PER_ROLE" \
python3 <<'PY'
import base64
import concurrent.futures
import hashlib
import hmac
import json
import os
import sys
import time
import urllib.request

graphql_url = os.environ["GRAPHQL_URL"]
jwt_secret = os.environ["JWT_SECRET"].encode()
jwt_issuer = os.environ["JWT_ISSUER"]
jwt_audience = os.environ["JWT_AUDIENCE"]
requests_per_worker = int(os.environ["REQUESTS_PER_WORKER"])
workers_per_role = int(os.environ["WORKERS_PER_ROLE"])

query = json.dumps({
    "query": "query Accounts($tenant: String!) { jwt_accounts(where: { tenant_id: { _eq: $tenant } }, order_by: [{ id: asc }]) { id tenant_id owner } }"
}).encode()

def b64url(data: bytes) -> str:
    return base64.urlsafe_b64encode(data).rstrip(b"=").decode()

def make_token(role: str, tenant: str) -> str:
    now = int(time.time())
    header = b64url(json.dumps({"alg": "HS256", "typ": "JWT"}, separators=(",", ":")).encode())
    payload = b64url(json.dumps({
        "iss": jwt_issuer,
        "aud": jwt_audience,
        "role": role,
        "tenant_id": tenant,
        "iat": now,
        "nbf": now - 1,
        "exp": now + 3600,
    }, separators=(",", ":")).encode())
    signed = f"{header}.{payload}".encode()
    sig = b64url(hmac.new(jwt_secret, signed, hashlib.sha256).digest())
    return f"{header}.{payload}.{sig}"

tokens = {
    "tenant-a": make_token("jwt_role_a", "tenant-a"),
    "tenant-b": make_token("jwt_role_b", "tenant-b"),
}

expected_ids = {
    "tenant-a": [1],
    "tenant-b": [2],
}

def run_worker(tenant: str) -> tuple[str, float]:
    token = tokens[tenant]
    body = json.dumps({
        "query": "query Accounts($tenant: String!) { jwt_accounts(where: { tenant_id: { _eq: $tenant } }, order_by: [{ id: asc }]) { id tenant_id owner } }",
        "variables": {"tenant": tenant},
    }).encode()
    started = time.time()
    for _ in range(requests_per_worker):
        req = urllib.request.Request(
            graphql_url,
            data=body,
            headers={
                "Content-Type": "application/json",
                "Authorization": f"Bearer {token}",
            },
            method="POST",
        )
        with urllib.request.urlopen(req, timeout=10) as resp:
            payload = json.loads(resp.read().decode())
        rows = payload["data"]["jwt_accounts"]
        ids = [row["id"] for row in rows]
        tenants = {row["tenant_id"] for row in rows}
        if ids != expected_ids[tenant] or tenants != {tenant}:
            raise RuntimeError(f"tenant isolation failed for {tenant}: {payload}")
    return tenant, time.time() - started

started = time.time()
with concurrent.futures.ThreadPoolExecutor(max_workers=workers_per_role * 2) as pool:
    futures = []
    for tenant in ("tenant-a", "tenant-b"):
        for _ in range(workers_per_role):
            futures.append(pool.submit(run_worker, tenant))
    durations = [future.result() for future in futures]
elapsed = time.time() - started
total_requests = requests_per_worker * workers_per_role * 2
qps = total_requests / elapsed if elapsed > 0 else 0
print(f"ok jwt mixed-role soak ({total_requests} requests, {qps:.2f} req/s)")
for tenant, duration in durations:
    print(f"  worker {tenant} completed in {duration:.3f}s")
PY

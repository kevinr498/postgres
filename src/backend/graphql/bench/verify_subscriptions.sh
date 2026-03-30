#!/usr/bin/env bash
set -euo pipefail

PGHOST="${PGHOST:-127.0.0.1}"
PGPORT="${PGPORT:-55484}"
PGDATABASE="${PGDATABASE:-postgres}"
PGUSER="${PGUSER:-postgres}"
GRAPHQL_WS_HOST="${GRAPHQL_WS_HOST:-127.0.0.1}"
GRAPHQL_WS_PORT="${GRAPHQL_WS_PORT:-8084}"
GRAPHQL_WS_PATH="${GRAPHQL_WS_PATH:-/graphql/ws}"

psql_cmd() {
  psql "postgresql://${PGUSER}@${PGHOST}:${PGPORT}/${PGDATABASE}?sslmode=disable" "$@"
}

require_python() {
  if ! command -v python3 >/dev/null 2>&1; then
    echo "python3 is required for verify_subscriptions.sh" >&2
    exit 1
  fi
}

seed_fixture() {
  psql_cmd <<'SQL'
set client_min_messages = warning;

drop table if exists public.verify_sub_users;

create table public.verify_sub_users (
  id int primary key,
  name text not null
);

insert into public.verify_sub_users(id, name) values (1, 'alice');
SQL
}

main() {
  require_python
  seed_fixture

  python3 - "$PGHOST" "$PGPORT" "$PGDATABASE" "$PGUSER" \
    "$GRAPHQL_WS_HOST" "$GRAPHQL_WS_PORT" "$GRAPHQL_WS_PATH" <<'PY'
import base64
import hashlib
import json
import os
import socket
import struct
import subprocess
import sys
import time

pg_host, pg_port, pg_db, pg_user, ws_host, ws_port, ws_path = sys.argv[1:]

def recv_http_headers(sock):
    buf = b""
    while b"\r\n\r\n" not in buf:
        chunk = sock.recv(4096)
        if not chunk:
            raise RuntimeError("websocket handshake closed early")
        buf += chunk
    return buf.decode("utf-8", "replace")

def ws_send_text(sock, obj):
    payload = json.dumps(obj, separators=(",", ":")).encode("utf-8")
    frame = bytearray()
    frame.append(0x81)
    mask_bit = 0x80
    length = len(payload)
    if length < 126:
        frame.append(mask_bit | length)
    elif length <= 0xFFFF:
        frame.append(mask_bit | 126)
        frame.extend(struct.pack("!H", length))
    else:
        frame.append(mask_bit | 127)
        frame.extend(struct.pack("!Q", length))
    mask = os.urandom(4)
    frame.extend(mask)
    frame.extend(bytes(b ^ mask[i % 4] for i, b in enumerate(payload)))
    sock.sendall(frame)

def ws_recv_frame(sock, timeout=10.0):
    sock.settimeout(timeout)
    first = sock.recv(2)
    if len(first) < 2:
        raise RuntimeError("short websocket frame header")
    opcode = first[0] & 0x0F
    masked = (first[1] & 0x80) != 0
    length = first[1] & 0x7F
    if length == 126:
        length = struct.unpack("!H", sock.recv(2))[0]
    elif length == 127:
        length = struct.unpack("!Q", sock.recv(8))[0]
    if masked:
        mask = sock.recv(4)
    else:
        mask = None
    payload = b""
    while len(payload) < length:
        payload += sock.recv(length - len(payload))
    if mask is not None:
        payload = bytes(b ^ mask[i % 4] for i, b in enumerate(payload))
    return opcode, payload

def ws_recv_json(sock, timeout=10.0):
    while True:
        opcode, payload = ws_recv_frame(sock, timeout)
        if opcode == 0x9:
            pong = bytearray([0x8A, len(payload)])
            pong.extend(payload)
            sock.sendall(pong)
            continue
        if opcode == 0x8:
            raise RuntimeError("websocket closed unexpectedly")
        if opcode != 0x1:
            continue
        return json.loads(payload.decode("utf-8"))

def psql(sql):
    dsn = f"postgresql://{pg_user}@{pg_host}:{pg_port}/{pg_db}?sslmode=disable"
    subprocess.run(["psql", dsn, "-v", "ON_ERROR_STOP=1", "-c", sql], check=True)

sock = socket.create_connection((ws_host, int(ws_port)), timeout=10.0)
key = base64.b64encode(os.urandom(16)).decode("ascii")
request = (
    f"GET {ws_path} HTTP/1.1\r\n"
    f"Host: {ws_host}:{ws_port}\r\n"
    "Upgrade: websocket\r\n"
    "Connection: Upgrade\r\n"
    f"Sec-WebSocket-Key: {key}\r\n"
    "Sec-WebSocket-Version: 13\r\n"
    "Sec-WebSocket-Protocol: graphql-transport-ws\r\n"
    "\r\n"
).encode("utf-8")
sock.sendall(request)
headers = recv_http_headers(sock)
expected_accept = base64.b64encode(
    hashlib.sha1((key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode("ascii")).digest()
).decode("ascii")
if "101 Switching Protocols" not in headers:
    raise RuntimeError(f"websocket upgrade failed: {headers}")
if f"Sec-WebSocket-Accept: {expected_accept}" not in headers:
    raise RuntimeError("unexpected websocket accept header")

ws_send_text(sock, {"type": "connection_init"})
msg = ws_recv_json(sock)
if msg.get("type") != "connection_ack":
    raise RuntimeError(f"expected connection_ack, got {msg}")

ws_send_text(
    sock,
    {
        "id": "sub-1",
        "type": "subscribe",
        "payload": {
            "query": "subscription WatchUsers { verify_sub_users(order_by: [{ id: asc }]) { id name } }",
            "operationName": "WatchUsers",
        },
    },
)

initial = ws_recv_json(sock, timeout=10.0)
if initial.get("type") != "next":
    raise RuntimeError(f"expected initial next, got {initial}")
initial_ids = [row["id"] for row in initial["payload"]["data"]["verify_sub_users"]]
if initial_ids != [1]:
    raise RuntimeError(f"FAIL subscription initial snapshot: {initial_ids}")

psql("insert into public.verify_sub_users(id, name) values (2, 'bob')")

updated = ws_recv_json(sock, timeout=10.0)
if updated.get("type") != "next":
    raise RuntimeError(f"expected updated next, got {updated}")
updated_ids = [row["id"] for row in updated["payload"]["data"]["verify_sub_users"]]
if updated_ids != [1, 2]:
    raise RuntimeError(f"FAIL subscription updated snapshot: {updated_ids}")

ws_send_text(sock, {"id": "sub-1", "type": "complete"})
time.sleep(0.2)
sock.close()

print("ok websocket subscription initial snapshot")
print("ok websocket subscription updated snapshot")
print("all subscription verification checks passed")
PY
}

main "$@"

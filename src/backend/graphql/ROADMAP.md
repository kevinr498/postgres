# GraphQL Backend Roadmap

This file tracks what is still needed to reach the finished C-native GraphQL system inside `postgres-neo`.

## What exists now

- Backend GraphQL subsystem initialization
- Invalidation-aware schema cache lifecycle
- Catalog-driven table and column discovery
- Foreign key relationship discovery with 1:1 vs 1:many detection
- ACL and RLS-aware permission floor
- Config-backed role policy file loader for table, column, and row-filter metadata
- C-native parser for a useful GraphQL query subset
- Schema-resolved query plan IR with relationship and row-filter metadata
- Parse -> compile -> execute entrypoint for query text
- SPI-backed execution for nested query plans
- Row-filter policy enforcement in generated SQL
- Batched single-key relationship hydration to avoid per-parent child queries
- GraphQL-visible type mapping for scalars, enums, arrays, json/jsonb, ranges, and composites
- Generated per-relation input object metadata for filters, inserts, updates, and order-by

## Remaining work to reach the target product

1. Full introspection and schema completeness
- Implement proper `__schema` and `__type` support.
- Expose enums cleanly and complete the schema shape expected by real GraphQL clients.
- Finish input type generation across arrays, json/jsonb, enums, ranges, and composites.
- Keep schema objects safe and current under DDL/catalog invalidation.

2. Filtering, ordering, pagination, and aggregates
- Add first-class filter arguments instead of forcing SQL-shaped access patterns.
- Expand order-by and pagination inputs into client-usable query capabilities.
- Add aggregate fields and aggregate-aware planning.
- Push filters, ordering, limits, and aggregates down into generated execution plans.
- Introduce cost-aware planning for deeper nested retrieval.

3. Mutations
- Add insert, update, delete, and upsert execution paths.
- Enforce policy checks across all mutation paths.
- Respect defaults, generated columns, triggers, FK constraints, and transaction semantics.
- Support nested writes only where they are predictable and safe.

4. Permissions hardening
- Finish row-filter handling across all execution paths, not only the current read path.
- Tighten table and column policy semantics and validation.
- Support GraphQL role mapping that can live alongside or above raw database roles.
- Connect the policy model to the eventual auth and traffic-manager identity flow.
- Preserve PostgreSQL ACL/RLS as the minimum security floor.

5. Relationship execution expansion
- Extend the current no-N+1 path beyond single-key batching.
- Support broader multi-key and deeper nested relationship batching.
- Add nested filtering and nested ordering through relationships.
- Improve planning for one-to-one, one-to-many, and many-to-one traversal.
- Add relationship aggregates where useful.

6. Subscriptions
- Add subscription operation support in the parser and planner.
- Choose and implement a transport, likely WebSocket or SSE.
- Add a database event source, likely logical decoding, `LISTEN/NOTIFY`, or trigger-backed streams.
- Build role-aware long-lived session handling, fanout, reconnect, and cleanup behavior.

7. HTTP surface hardening
- Harden routing, request parsing, response writing, and protocol error mapping.
- Move the current static HTTP configuration into proper server configuration/GUC handling.
- Add observability for request lifecycle, parse/plan/execute timing, and failures.
- Add request limits, timeouts, cancellation, and keepalive handling.

8. Test coverage
- Add unit tests for parser, schema generation, policy parsing, and permission checks.
- Add integration tests for DDL-driven schema regeneration.
- Add integration tests for nested traversal, batching, policy enforcement, and HTTP behavior.
- Add regression coverage for mutations and eventual subscription behavior.
- Add concurrency, invalidation, and memory-lifetime testing under schema churn.

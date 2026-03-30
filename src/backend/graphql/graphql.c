/*-------------------------------------------------------------------------
 *
 * graphql.c
 *	  GraphQL subsystem lifecycle and cache invalidation.
 *
 * Portions Copyright (c) 2026, PostgreSQL Global Development Group
 *
 *-------------------------------------------------------------------------
 */

#include "postgres.h"

#include "commands/async.h"
#include "executor/executor.h"
#include "graphql/graphql.h"

#include "miscadmin.h"
#include "nodes/parsenodes.h"
#include "parser/parsetree.h"
#include "utils/guc.h"
#include "utils/inval.h"
#include "utils/syscache.h"

static bool graphql_initialized = false;
static bool graphql_postmaster_initialized = false;
static bool graphql_cache_dirty = true;
static uint64 graphql_cache_generation = 1;
static bool graphql_gucs_initialized = false;
static ExecutorFinish_hook_type prev_ExecutorFinish_hook = NULL;

bool		GraphQLHTTPEnabled = true;
int			GraphQLHTTPPort = 8084;
int			GraphQLHTTPWorkers = 4;
int			GraphQLHTTPKeepAliveTimeoutMs = 5000;
int			GraphQLHTTPMaxKeepAliveRequests = 1000;
int			GraphQLHTTPMinFreeProcs = 8;
bool		GraphQLHTTPLogConnections = false;
char	   *GraphQLHTTPListenAddress = "127.0.0.1";
char	   *GraphQLHTTPDatabase = "postgres";
bool		GraphQLJWTRequire = false;
char	   *GraphQLAdminPassword = NULL;
char	   *GraphQLJWTSecret = NULL;
char	   *GraphQLJWTIssuer = NULL;
char	   *GraphQLJWTAudience = NULL;
char	   *GraphQLJWTRoleClaim = "role";
char	   *GraphQLJWTClaimsPrefix = "jwt.claim";
bool		GraphQLLogPerfStats = false;
char	   *GraphQLSubscriptionChannelPrefix = "graphql_rel";
int			GraphQLWebsocketIdleTimeoutMs = 30000;
bool		GraphQLResponseCacheEnabled = true;
int			GraphQLResponseCacheMaxBytes = 65536;
int			GraphQLResponseCacheMaxRows = 256;

static void GraphQLRelcacheCallback(Datum arg, Oid relid);
static void GraphQLSyscacheCallback(Datum arg, SysCacheIdentifier cacheid,
									uint32 hashvalue);
static void GraphQLExecutorFinish(QueryDesc *queryDesc);
static void GraphQLNotifyRelation(Oid relid);

void
InitGraphQLSubsystem(void)
{
	if (graphql_initialized)
		return;

	CacheRegisterRelcacheCallback(GraphQLRelcacheCallback, (Datum) 0);
	CacheRegisterSyscacheCallback(NAMESPACEOID, GraphQLSyscacheCallback, (Datum) 0);
	CacheRegisterSyscacheCallback(TYPEOID, GraphQLSyscacheCallback, (Datum) 0);
	CacheRegisterSyscacheCallback(ATTNUM, GraphQLSyscacheCallback, (Datum) 0);
	CacheRegisterSyscacheCallback(CONSTROID, GraphQLSyscacheCallback, (Datum) 0);
	CacheRegisterSyscacheCallback(AUTHOID, GraphQLSyscacheCallback, (Datum) 0);
	CacheRegisterSyscacheCallback(AUTHMEMROLEMEM, GraphQLSyscacheCallback, (Datum) 0);
	prev_ExecutorFinish_hook = ExecutorFinish_hook;
	ExecutorFinish_hook = GraphQLExecutorFinish;

	graphql_initialized = true;
}

void
InitGraphQLPostmaster(void)
{
	if (graphql_postmaster_initialized)
		return;

	if (!graphql_gucs_initialized)
	{
		MarkGUCPrefixReserved("graphql");
		DefineCustomBoolVariable("graphql.http_enabled",
								 "Enable the native GraphQL HTTP ingress.",
								 NULL,
								 &GraphQLHTTPEnabled,
								 true,
								 PGC_SIGHUP,
								 0,
								 NULL,
								 NULL,
								 NULL);
		DefineCustomIntVariable("graphql.http_port",
								"Port for the native GraphQL HTTP ingress.",
								NULL,
								&GraphQLHTTPPort,
								8084,
								1,
								65535,
								PGC_SIGHUP,
								0,
								NULL,
								NULL,
								NULL);
		DefineCustomIntVariable("graphql.http_workers",
								"Number of native GraphQL HTTP ingress workers.",
								NULL,
								&GraphQLHTTPWorkers,
								4,
								1,
								1024,
								PGC_SIGHUP,
								0,
								NULL,
								NULL,
								NULL);
		DefineCustomIntVariable("graphql.http_keepalive_timeout_ms",
								"How long an idle GraphQL HTTP keep-alive connection may wait for the next request.",
								NULL,
								&GraphQLHTTPKeepAliveTimeoutMs,
								5000,
								0,
								300000,
								PGC_SIGHUP,
								0,
								NULL,
								NULL,
								NULL);
		DefineCustomIntVariable("graphql.http_max_keepalive_requests",
								"Maximum number of GraphQL HTTP requests served on one keep-alive connection before forcing close.",
								NULL,
								&GraphQLHTTPMaxKeepAliveRequests,
								1000,
								0,
								1000000,
								PGC_SIGHUP,
								0,
								NULL,
								NULL,
								NULL);
		DefineCustomIntVariable("graphql.http_min_free_procs",
								"Minimum free backend process slots to preserve before GraphQL HTTP stops honoring keep-alive.",
								NULL,
								&GraphQLHTTPMinFreeProcs,
								8,
								0,
								1024,
								PGC_SIGHUP,
								0,
								NULL,
								NULL,
								NULL);
		DefineCustomBoolVariable("graphql.http_log_connections",
								 "Log one summary line for each GraphQL HTTP connection.",
								 NULL,
								 &GraphQLHTTPLogConnections,
								 false,
								 PGC_SUSET,
								 0,
								 NULL,
								 NULL,
								 NULL);
		DefineCustomStringVariable("graphql.http_listen_address",
								   "Listen address for the native GraphQL HTTP ingress.",
								   NULL,
								   &GraphQLHTTPListenAddress,
								   "127.0.0.1",
								   PGC_SIGHUP,
								   0,
								   NULL,
								   NULL,
								   NULL);
		DefineCustomStringVariable("graphql.http_database",
								   "Database name used by GraphQL HTTP workers.",
								   NULL,
								   &GraphQLHTTPDatabase,
								   "postgres",
								   PGC_SIGHUP,
								   0,
								   NULL,
								   NULL,
								   NULL);
		DefineCustomBoolVariable("graphql.jwt_require",
								 "Require JWT authentication for GraphQL HTTP requests.",
								 NULL,
								 &GraphQLJWTRequire,
								 false,
								 PGC_SIGHUP,
								 0,
								 NULL,
								 NULL,
								 NULL);
		DefineCustomStringVariable("graphql.admin_password",
								   "Shared admin password accepted over HTTP Basic auth for GraphQL requests.",
								   NULL,
								   &GraphQLAdminPassword,
								   NULL,
								   PGC_SIGHUP,
								   GUC_SUPERUSER_ONLY,
								   NULL,
								   NULL,
								   NULL);
		DefineCustomStringVariable("graphql.jwt_secret",
								   "Shared secret used to verify HS256 GraphQL JWTs.",
								   NULL,
								   &GraphQLJWTSecret,
								   NULL,
								   PGC_SIGHUP,
								   GUC_SUPERUSER_ONLY,
								   NULL,
								   NULL,
								   NULL);
		DefineCustomStringVariable("graphql.jwt_issuer",
								   "Expected issuer claim for GraphQL JWTs.",
								   NULL,
								   &GraphQLJWTIssuer,
								   NULL,
								   PGC_SIGHUP,
								   0,
								   NULL,
								   NULL,
								   NULL);
		DefineCustomStringVariable("graphql.jwt_audience",
								   "Expected audience claim for GraphQL JWTs.",
								   NULL,
								   &GraphQLJWTAudience,
								   NULL,
								   PGC_SIGHUP,
								   0,
								   NULL,
								   NULL,
								   NULL);
		DefineCustomStringVariable("graphql.jwt_role_claim",
								   "JWT claim name used to select the effective GraphQL role.",
								   NULL,
								   &GraphQLJWTRoleClaim,
								   "role",
								   PGC_SIGHUP,
								   0,
								   NULL,
								   NULL,
								   NULL);
		DefineCustomStringVariable("graphql.jwt_claims_prefix",
								   "Prefix for request-local GUC settings populated from verified JWT claims.",
								   NULL,
								   &GraphQLJWTClaimsPrefix,
								   "jwt.claim",
								   PGC_SIGHUP,
								   0,
								   NULL,
								   NULL,
								   NULL);
		DefineCustomBoolVariable("graphql.log_perf_stats",
								 "Log GraphQL cache/materialization timing for each request.",
								 NULL,
								 &GraphQLLogPerfStats,
								 false,
								 PGC_SUSET,
								 0,
								 NULL,
								 NULL,
								 NULL);
		DefineCustomBoolVariable("graphql.response_cache_enabled",
								 "Enable caching for small read-only GraphQL responses.",
								 NULL,
								 &GraphQLResponseCacheEnabled,
								 true,
								 PGC_SUSET,
								 0,
								 NULL,
								 NULL,
								 NULL);
		DefineCustomIntVariable("graphql.response_cache_max_bytes",
								"Maximum response size in bytes eligible for GraphQL response caching.",
								NULL,
								&GraphQLResponseCacheMaxBytes,
								65536,
								0,
								1024 * 1024 * 16,
								PGC_SUSET,
								0,
								NULL,
								NULL,
								NULL);
		DefineCustomIntVariable("graphql.response_cache_max_rows",
								"Maximum top-level row count eligible for GraphQL response caching.",
								NULL,
								&GraphQLResponseCacheMaxRows,
								256,
								0,
								1024 * 1024,
								PGC_SUSET,
								0,
								NULL,
								NULL,
								NULL);
		DefineCustomStringVariable("graphql.subscription_channel_prefix",
								   "Channel prefix used for GraphQL relation change notifications.",
								   NULL,
								   &GraphQLSubscriptionChannelPrefix,
								   "graphql_rel",
								   PGC_SIGHUP,
								   0,
								   NULL,
								   NULL,
								   NULL);
		DefineCustomIntVariable("graphql.websocket_idle_timeout_ms",
								"How long an idle GraphQL WebSocket connection may sit without activity before the server pings and eventually closes it.",
								NULL,
								&GraphQLWebsocketIdleTimeoutMs,
								30000,
								1000,
								3600000,
								PGC_SIGHUP,
								0,
								NULL,
								NULL,
								NULL);
		graphql_gucs_initialized = true;
	}

	graphql_postmaster_initialized = true;
}

void
GraphQLInvalidateSchemaCache(void)
{
	graphql_cache_dirty = true;
	graphql_cache_generation++;
}

uint64
GraphQLGetSchemaCacheGeneration(void)
{
	if (!graphql_initialized)
		InitGraphQLSubsystem();

	return graphql_cache_generation;
}

bool
GraphQLSchemaCacheIsDirty(void)
{
	if (!graphql_initialized)
		InitGraphQLSubsystem();

	return graphql_cache_dirty;
}

void
GraphQLMarkSchemaCacheClean(void)
{
	graphql_cache_dirty = false;
}

char *
GraphQLBuildSubscriptionChannel(Oid dboid, Oid relid, MemoryContext mcxt)
{
	return MemoryContextStrdup(mcxt,
							   psprintf("%s_%u_%u",
										GraphQLSubscriptionChannelPrefix,
										dboid,
										relid));
}

static void
GraphQLRelcacheCallback(Datum arg, Oid relid)
{
	GraphQLInvalidateSchemaCache();
}

static void
GraphQLSyscacheCallback(Datum arg, SysCacheIdentifier cacheid, uint32 hashvalue)
{
	GraphQLInvalidateSchemaCache();
}

static void
GraphQLExecutorFinish(QueryDesc *queryDesc)
{
	ListCell   *lc;
	bool		notified_any = false;

	if (prev_ExecutorFinish_hook)
		prev_ExecutorFinish_hook(queryDesc);
	else
		standard_ExecutorFinish(queryDesc);

	if (queryDesc == NULL ||
		queryDesc->plannedstmt == NULL ||
		queryDesc->estate == NULL ||
		queryDesc->estate->es_processed == 0)
		return;

	if (queryDesc->operation != CMD_INSERT &&
		queryDesc->operation != CMD_UPDATE &&
		queryDesc->operation != CMD_DELETE)
		return;

	foreach(lc, queryDesc->plannedstmt->resultRelations)
	{
		Index		rti = lfirst_int(lc);
		RangeTblEntry *rte;

		if (rti <= 0 || rti > list_length(queryDesc->plannedstmt->rtable))
			continue;

		rte = rt_fetch(rti, queryDesc->plannedstmt->rtable);
		if (rte == NULL || rte->relid == InvalidOid)
			continue;

		GraphQLNotifyRelation(rte->relid);
		notified_any = true;
	}

	if (!notified_any && queryDesc->estate != NULL)
	{
		foreach(lc, queryDesc->estate->es_opened_result_relations)
		{
			ResultRelInfo *resultRelInfo = lfirst(lc);

			if (resultRelInfo == NULL || resultRelInfo->ri_RelationDesc == NULL)
				continue;
			GraphQLNotifyRelation(resultRelInfo->ri_RelationDesc->rd_id);
			notified_any = true;
		}
	}
}

static void
GraphQLNotifyRelation(Oid relid)
{
	char	   *channel;

	if (!OidIsValid(relid))
		return;

	channel = GraphQLBuildSubscriptionChannel(MyDatabaseId, relid,
											  CurrentMemoryContext);
	Async_Notify(channel, "");
}

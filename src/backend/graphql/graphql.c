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

#include "graphql/graphql.h"

#include "utils/guc.h"
#include "utils/inval.h"
#include "utils/syscache.h"

static bool graphql_initialized = false;
static bool graphql_postmaster_initialized = false;
static bool graphql_cache_dirty = true;
static uint64 graphql_cache_generation = 1;
static bool graphql_gucs_initialized = false;

bool		GraphQLHTTPEnabled = true;
int			GraphQLHTTPPort = 8084;
int			GraphQLHTTPWorkers = 4;
char	   *GraphQLHTTPListenAddress = "127.0.0.1";
char	   *GraphQLHTTPDatabase = "postgres";
bool		GraphQLLogPerfStats = false;

static void GraphQLRelcacheCallback(Datum arg, Oid relid);
static void GraphQLSyscacheCallback(Datum arg, SysCacheIdentifier cacheid,
									uint32 hashvalue);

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

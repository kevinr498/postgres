/*-------------------------------------------------------------------------
 *
 * executor.h
 *	  GraphQL execution entry points.
 *
 * Portions Copyright (c) 2026, PostgreSQL Global Development Group
 *
 *-------------------------------------------------------------------------
 */
#ifndef GRAPHQL_EXECUTOR_H
#define GRAPHQL_EXECUTOR_H

#include "postgres.h"

#include "graphql/graphql.h"
#include "graphql/plan.h"
#include "utils/jsonb.h"

extern Jsonb *GraphQLExecuteRequest(const char *query_text,
									const char *operation_name,
									const char *variables_json,
									Oid roleid,
									MemoryContext mcxt,
									char **error_message);
extern Jsonb *GraphQLExecuteQueryText(const char *query_text,
									  Oid roleid,
									  MemoryContext mcxt,
									  char **error_message);
extern Jsonb *GraphQLExecuteCompiledQuery(const GraphQLCompiledQuery *query,
										  MemoryContext mcxt,
										  char **error_message);

#endif							/* GRAPHQL_EXECUTOR_H */

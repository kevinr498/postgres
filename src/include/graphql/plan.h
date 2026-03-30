/*-------------------------------------------------------------------------
 *
 * plan.h
 *	  GraphQL query plan types and entry points.
 *
 * Portions Copyright (c) 2026, PostgreSQL Global Development Group
 *
 *-------------------------------------------------------------------------
 */
#ifndef GRAPHQL_PLAN_H
#define GRAPHQL_PLAN_H

#include "postgres.h"

#include "graphql/graphql.h"
#include "graphql/parser.h"
#include "nodes/pg_list.h"
#include "utils/memutils.h"

typedef enum GraphQLPlanNodeKind
{
	GRAPHQL_PLAN_ROOT,
	GRAPHQL_PLAN_COLUMN,
	GRAPHQL_PLAN_RELATIONSHIP,
	GRAPHQL_PLAN_MUTATION_INSERT,
	GRAPHQL_PLAN_MUTATION_UPDATE,
	GRAPHQL_PLAN_MUTATION_DELETE,
	GRAPHQL_PLAN_AGGREGATE,
	GRAPHQL_PLAN_INTROSPECTION_SCHEMA,
	GRAPHQL_PLAN_INTROSPECTION_TYPE
} GraphQLPlanNodeKind;

typedef struct GraphQLPlanNode
{
	GraphQLPlanNodeKind kind;
	char	   *field_name;
	char	   *response_name;
	Oid			relid;
	AttrNumber	attnum;
	bool		is_array;
	int			nkeys;
	AttrNumber	source_keys[INDEX_MAX_KEYS];
	AttrNumber	target_keys[INDEX_MAX_KEYS];
	List	   *arguments;		/* GraphQLArgument */
	List	   *children;		/* GraphQLPlanNode */
	List	   *introspection_fields;	/* GraphQLField */
	char	   *type_name;
	char	   *row_filter;
	GraphQLValue *mutation_objects;
	GraphQLValue *mutation_where;
	GraphQLValue *mutation_set;
	GraphQLValue *query_order_by;
	GraphQLValue *query_limit;
	GraphQLValue *query_offset;
	bool		mutation_return_affected_rows;
} GraphQLPlanNode;

typedef struct GraphQLCompiledQuery
{
	MemoryContext mcxt;
	GraphQLOperationType operation_type;
	char	   *operation_name;
	const GraphQLSchema *schema;
	List	   *roots;			/* GraphQLPlanNode */
} GraphQLCompiledQuery;

extern GraphQLCompiledQuery *GraphQLCompileDocument(const GraphQLSchema *schema,
													Oid roleid,
													const GraphQLDocument *document,
													const char *operation_name,
													MemoryContext mcxt,
													char **error_message);

#endif							/* GRAPHQL_PLAN_H */

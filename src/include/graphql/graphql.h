/*-------------------------------------------------------------------------
 *
 * graphql.h
 *	  Internal GraphQL subsystem interfaces.
 *
 * Portions Copyright (c) 2026, PostgreSQL Global Development Group
 *
 * src/include/graphql/graphql.h
 *
 *-------------------------------------------------------------------------
 */
#ifndef GRAPHQL_GRAPHQL_H
#define GRAPHQL_GRAPHQL_H

#include "postgres.h"

#include "datatype/timestamp.h"
#include "executor/executor.h"
#include "nodes/pg_list.h"
#include "utils/memutils.h"
#include "utils/rel.h"

typedef enum GraphQLTypeMappingKind
{
	GRAPHQL_TYPE_UNKNOWN,
	GRAPHQL_TYPE_SCALAR,
	GRAPHQL_TYPE_ENUM,
	GRAPHQL_TYPE_ARRAY,
	GRAPHQL_TYPE_JSON,
	GRAPHQL_TYPE_RANGE,
	GRAPHQL_TYPE_COMPOSITE
} GraphQLTypeMappingKind;

typedef struct GraphQLEnumValueInfo
{
	char	   *label;
	char	   *description;
} GraphQLEnumValueInfo;

typedef struct GraphQLNamedTypeInfo
{
	Oid			type_id;
	Oid			base_type_id;
	Oid			element_type_id;
	char		typtype;
	char		typcategory;
	GraphQLTypeMappingKind mapping_kind;
	char	   *schema_name;
	char	   *pg_name;
	char	   *graphql_name;
	char	   *graphql_input_name;
	char	   *description;
	List	   *enum_values;	/* List of GraphQLEnumValueInfo */
} GraphQLNamedTypeInfo;

typedef enum GraphQLInputObjectKind
{
	GRAPHQL_INPUT_FILTER,
	GRAPHQL_INPUT_INSERT,
	GRAPHQL_INPUT_UPDATE,
	GRAPHQL_INPUT_ORDER_BY
} GraphQLInputObjectKind;

typedef struct GraphQLInputFieldInfo
{
	AttrNumber	attnum;
	char	   *field_name;
	char	   *graphql_type_name;
	char	   *description;
	char	   *default_value;
	bool		not_null;
	bool		is_list;
} GraphQLInputFieldInfo;

typedef struct GraphQLInputObjectInfo
{
	Oid			relid;
	GraphQLInputObjectKind kind;
	char	   *graphql_name;
	char	   *description;
	List	   *fields;		/* List of GraphQLInputFieldInfo */
} GraphQLInputObjectInfo;

typedef struct GraphQLColumnInfo
{
	AttrNumber	attnum;
	char	   *column_name;
	char	   *graphql_name;
	Oid			type_id;
	Oid			base_type_id;
	Oid			element_type_id;
	int32		type_mod;
	char		typtype;
	char		typcategory;
	GraphQLTypeMappingKind mapping_kind;
	char	   *graphql_type_name;
	char	   *graphql_input_type_name;
	char	   *description;
	char	   *default_value;
	bool		not_null;
	bool		selectable;
	bool		insertable;
	bool		updatable;
} GraphQLColumnInfo;

typedef struct GraphQLRelationshipInfo
{
	Oid			constraint_id;
	Oid			source_relid;
	Oid			target_relid;
	char	   *field_name;
	char	   *description;
	bool		is_array;
	bool		is_inbound;
	bool		is_one_to_one;
	int			nkeys;
	AttrNumber	source_keys[INDEX_MAX_KEYS];
	AttrNumber	target_keys[INDEX_MAX_KEYS];
} GraphQLRelationshipInfo;

typedef struct GraphQLTypeInfo
{
	Oid			relid;
	Oid			namespace_id;
	char		relkind;
	char	   *schema_name;
	char	   *relation_name;
	char	   *graphql_name;
	char	   *description;
	bool		selectable;
	bool		insertable;
	bool		updatable;
	bool		deletable;
	bool		row_security_enabled;
	char	   *filter_input_name;
	char	   *insert_input_name;
	char	   *update_input_name;
	char	   *order_by_input_name;
	List	   *columns;		/* List of GraphQLColumnInfo */
	List	   *relationships;	/* List of GraphQLRelationshipInfo */
} GraphQLTypeInfo;

typedef struct GraphQLSchema
{
	MemoryContext mcxt;
	uint64		generation;
	TimestampTz built_at;
	Oid			role_id;
	List	   *named_types;	/* List of GraphQLNamedTypeInfo */
	List	   *input_objects;	/* List of GraphQLInputObjectInfo */
	List	   *types;			/* List of GraphQLTypeInfo */
} GraphQLSchema;

/*
 * GraphQL permissions are a layered decision:
 * 1. PostgreSQL ACL/RLS remains the hard floor.
 * 2. A GraphQL-specific config policy can further reduce row/column exposure.
 */
typedef struct GraphQLRelationPermissions
{
	bool		selectable;
	bool		insertable;
	bool		updatable;
	bool		deletable;
	bool		row_security_enabled;
} GraphQLRelationPermissions;

typedef enum GraphQLPolicyPrivilege
{
	GRAPHQL_POLICY_SELECT = (1 << 0),
	GRAPHQL_POLICY_INSERT = (1 << 1),
	GRAPHQL_POLICY_UPDATE = (1 << 2),
	GRAPHQL_POLICY_DELETE = (1 << 3)
} GraphQLPolicyPrivilege;

extern void InitGraphQLSubsystem(void);
extern void InitGraphQLPostmaster(void);
extern void GraphQLHTTPRegister(void);
extern void GraphQLHTTPMain(Datum main_arg);
extern pg_noreturn void GraphQLHTTPBackendMain(void);
extern void GraphQLInvalidateSchemaCache(void);
extern GraphQLSchema *GetGraphQLSchemaSnapshot(Oid roleid);

extern bool GraphQLHTTPEnabled;
extern int	GraphQLHTTPPort;
extern int	GraphQLHTTPWorkers;
extern int	GraphQLHTTPKeepAliveTimeoutMs;
extern int	GraphQLHTTPMaxKeepAliveRequests;
extern int	GraphQLHTTPMinFreeProcs;
extern bool GraphQLHTTPLogConnections;
extern char *GraphQLHTTPListenAddress;
extern char *GraphQLHTTPDatabase;
extern bool GraphQLJWTRequire;
extern char *GraphQLAdminPassword;
extern char *GraphQLJWTSecret;
extern char *GraphQLJWTIssuer;
extern char *GraphQLJWTAudience;
extern char *GraphQLJWTRoleClaim;
extern char *GraphQLJWTClaimsPrefix;
extern bool GraphQLLogPerfStats;
extern char *GraphQLSubscriptionChannelPrefix;
extern int	GraphQLWebsocketIdleTimeoutMs;
extern bool GraphQLResponseCacheEnabled;
extern int	GraphQLResponseCacheMaxBytes;
extern int	GraphQLResponseCacheMaxRows;

extern uint64 GraphQLGetSchemaCacheGeneration(void);
extern bool GraphQLSchemaCacheIsDirty(void);
extern void GraphQLMarkSchemaCacheClean(void);
extern char *GraphQLBuildSubscriptionChannel(Oid dboid, Oid relid,
											 MemoryContext mcxt);

extern bool GraphQLRelationIsSupported(char relkind);
extern bool GraphQLGetRelationPermissions(Oid relid, Oid roleid,
										 GraphQLRelationPermissions *perms);
extern bool GraphQLColumnIsSelectable(Oid relid, AttrNumber attnum, Oid roleid);
extern bool GraphQLColumnIsInsertable(Oid relid, AttrNumber attnum, Oid roleid);
extern bool GraphQLColumnIsUpdatable(Oid relid, AttrNumber attnum, Oid roleid);
extern bool GraphQLPolicyAllowsRelationAction(Oid relid, Oid roleid,
											  GraphQLPolicyPrivilege privilege);
extern bool GraphQLPolicyAllowsColumnAction(Oid relid, AttrNumber attnum,
											Oid roleid,
											GraphQLPolicyPrivilege privilege);
extern bool GraphQLPolicyHasRowFilter(Oid relid, Oid roleid);
extern const char *GraphQLPolicyGetRowFilter(Oid relid, Oid roleid);

#endif							/* GRAPHQL_GRAPHQL_H */

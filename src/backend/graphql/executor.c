/*-------------------------------------------------------------------------
 *
 * executor.c
 *	  Execute compiled GraphQL plans using PostgreSQL native execution paths.
 *
 * Portions Copyright (c) 2026, PostgreSQL Global Development Group
 *
 *-------------------------------------------------------------------------
 */

#include "postgres.h"

#include <ctype.h>

#include "graphql/executor.h"

#include "common/hashfn.h"
#include "access/xact.h"
#include "access/sdir.h"
#include "access/table.h"
#include "access/tableam.h"
#include "access/genam.h"
#include "catalog/pg_index.h"
#include "executor/executor.h"
#include "executor/tstoreReceiver.h"
#include "executor/tuptable.h"
#include "lib/stringinfo.h"
#include "miscadmin.h"
#include "nodes/makefuncs.h"
#include "nodes/params.h"
#include "nodes/pg_list.h"
#include "nodes/value.h"
#include "parser/analyze.h"
#include "parser/parse_clause.h"
#include "parser/parse_collate.h"
#include "parser/parse_node.h"
#include "parser/parse_oper.h"
#include "parser/parse_relation.h"
#include "rewrite/rewriteHandler.h"
#include "tcop/dest.h"
#include "tcop/tcopprot.h"
#include "utils/acl.h"
#include "utils/builtins.h"
#include "utils/datum.h"
#include "utils/guc.h"
#include "utils/hsearch.h"
#include "utils/inval.h"
#include "utils/jsonb.h"
#include "utils/jsonfuncs.h"
#include "portability/instr_time.h"
#include "utils/lsyscache.h"
#include "utils/snapmgr.h"
#include "utils/memutils.h"
#include "utils/numeric.h"
#include "utils/plancache.h"
#include "utils/snapmgr.h"
#include "utils/tuplestore.h"
#include "utils/typcache.h"

typedef struct GraphQLExecFieldValue
{
	AttrNumber	attnum;
	char	   *response_name;
	Oid			type_id;
	Datum		value;
	bool		isnull;
	bool		emit;
} GraphQLExecFieldValue;

typedef struct GraphQLExecRelationshipValue
{
	char	   *field_name;
	bool		is_array;
	struct GraphQLExecObject **items;
	int			nitems;
} GraphQLExecRelationshipValue;

typedef struct GraphQLExecObject
{
	Oid			relid;
	char	   *join_key_text;
	GraphQLExecFieldValue *fields;
	int			nfields;
	GraphQLExecRelationshipValue *relationships;
	int			nrelationships;
} GraphQLExecObject;

typedef struct GraphQLExecNodeResult
{
	char	   *field_name;
	bool		is_array;
	bool		is_json_value;
	Jsonb	   *json_value;
	GraphQLExecObject **objects;
	int			nobjects;
} GraphQLExecNodeResult;

typedef struct GraphQLCompileCacheKey
{
	Oid			roleid;
	uint64		schema_generation;
	uint32		query_hash;
	uint32		operation_hash;
} GraphQLCompileCacheKey;

typedef struct GraphQLCompileCacheEntry
{
	GraphQLCompileCacheKey key;
	char	   *query_text;
	char	   *operation_name;
	GraphQLDocument *document;
	GraphQLCompiledQuery *compiled;
} GraphQLCompileCacheEntry;

typedef struct GraphQLResponseCacheKey
{
	Oid			roleid;
	uint64		schema_generation;
	uint32		query_hash;
	uint32		operation_hash;
} GraphQLResponseCacheKey;

typedef struct GraphQLResponseCacheEntry
{
	GraphQLResponseCacheKey key;
	char	   *query_text;
	char	   *operation_name;
	Jsonb	   *result;
} GraphQLResponseCacheEntry;

typedef struct GraphQLReadPlanCacheKey
{
	Oid			roleid;
	uint64		schema_generation;
	uint32		shape_hash;
} GraphQLReadPlanCacheKey;

typedef struct GraphQLReadPlanCacheEntry
{
	GraphQLReadPlanCacheKey key;
	char	   *shape_text;
	CachedPlanSource *plansource;
} GraphQLReadPlanCacheEntry;

typedef struct GraphQLRuntimeParam
{
	Oid			type_id;
	Datum		value;
	bool		isnull;
	bool		typbyval;
	int16		typlen;
} GraphQLRuntimeParam;

typedef struct GraphQLParamBuildState
{
	MemoryContext mcxt;
	GraphQLRuntimeParam *params;
	int			nparams;
	int			capacity;
} GraphQLParamBuildState;

static MemoryContext GraphQLExecCacheContext = NULL;
static HTAB *GraphQLCompileCacheHash = NULL;
static HTAB *GraphQLResponseCacheHash = NULL;
static HTAB *GraphQLReadPlanCacheHash = NULL;
static uint64 GraphQLExecCacheGeneration = 0;
static uint64 GraphQLCompileCacheHits = 0;
static uint64 GraphQLCompileCacheMisses = 0;
static uint64 GraphQLResponseCacheHits = 0;
static uint64 GraphQLResponseCacheMisses = 0;
static uint64 GraphQLReadPlanCacheHits = 0;
static uint64 GraphQLReadPlanCacheMisses = 0;

typedef struct GraphQLProjectionColumn
{
	AttrNumber	attnum;
	char	   *response_name;
	Oid			type_id;
	bool		emit;
} GraphQLProjectionColumn;

typedef struct GraphQLProjection
{
	GraphQLProjectionColumn *columns;
	int			ncolumns;
	int			capacity;
} GraphQLProjection;

typedef struct GraphQLRelationshipMatchEntry
{
	char	   *key_text;
	GraphQLExecRelationshipValue *relationship;
} GraphQLRelationshipMatchEntry;

static GraphQLExecNodeResult *execute_root_node(const GraphQLPlanNode *node,
												const GraphQLSchema *schema,
												MemoryContext mcxt,
												char **error_message);
static void graphql_exec_ensure_caches(uint64 schema_generation);
static uint32 graphql_exec_hash_text(const char *value);
static GraphQLCompileCacheEntry *graphql_compile_cache_lookup(Oid roleid,
															  uint64 schema_generation,
															  const char *query_text,
															  const char *operation_name);
static GraphQLCompileCacheEntry *graphql_compile_cache_store(Oid roleid,
															 uint64 schema_generation,
															 const char *query_text,
															 const char *operation_name,
															 GraphQLDocument *document,
															 GraphQLCompiledQuery *compiled);
static GraphQLResponseCacheEntry *graphql_response_cache_lookup(Oid roleid,
																uint64 schema_generation,
																const char *query_text,
																const char *operation_name);
static void graphql_response_cache_store(Oid roleid,
										 uint64 schema_generation,
										 const char *query_text,
										 const char *operation_name,
										 Jsonb *result);
static GraphQLReadPlanCacheEntry *graphql_read_plan_cache_lookup(Oid roleid,
																 uint64 schema_generation,
																 const char *shape_text);
static GraphQLReadPlanCacheEntry *graphql_read_plan_cache_store(Oid roleid,
																uint64 schema_generation,
																const char *shape_text,
																CachedPlanSource *plansource);
static Jsonb *graphql_copy_jsonb(Jsonb *source, MemoryContext mcxt);
static bool graphql_query_is_response_cacheable(const GraphQLCompiledQuery *query);
static bool graphql_result_fits_response_cache(Jsonb *result, int64 top_level_rows);
static Jsonb *graphql_execute_compiled_query_internal(const GraphQLCompiledQuery *query,
													  MemoryContext mcxt,
													  int64 *top_level_rows,
													  char **error_message);
static GraphQLCompiledQuery *clone_compiled_query(const GraphQLCompiledQuery *source,
												  MemoryContext mcxt);
static GraphQLPlanNode *clone_plan_node(const GraphQLPlanNode *source,
										MemoryContext mcxt);
static List *clone_argument_list(List *arguments, MemoryContext mcxt);
static GraphQLExecObject **execute_node_rows_planned(const GraphQLPlanNode *node,
													 int *nobjects,
													 bool include_join_key,
													 const AttrNumber *join_key_attnums,
													 int njoin_key_attnums,
													 GraphQLExecObject **join_parents,
													 int njoin_parents,
													 MemoryContext mcxt,
													 char **error_message);
static bool hydrate_relationships(GraphQLExecObject **parents, int nparents,
								  const GraphQLPlanNode *node,
								  MemoryContext mcxt,
								  char **error_message);
static void build_projection(const GraphQLPlanNode *node,
							 bool include_join_key,
							 const AttrNumber *join_key_attnums,
							 int njoin_key_attnums,
							 GraphQLProjection *projection,
							 MemoryContext mcxt);
static void add_projection_column(GraphQLProjection *projection,
								  Oid relid,
								  AttrNumber attnum,
								  const char *response_name,
								  bool emit,
								  MemoryContext mcxt);
static char *build_object_join_key(GraphQLExecObject *object,
								   const AttrNumber *attnums,
								   int nattnums);
static int compare_relationship_match_entries(const void *a, const void *b);
static GraphQLExecRelationshipValue *find_relationship_match(GraphQLRelationshipMatchEntry *entries,
															 int nentries,
															 const char *key_text);
static char *trim_in_place(char *value);
static bool split_row_filter_clauses(const char *predicate,
									 List **clauses,
									 MemoryContext mcxt);
static char *resolve_row_filter_rhs(const char *rhs,
									char **error_message);
static void graphql_append_plan_shape(StringInfo buf,
									  const GraphQLPlanNode *node,
									  bool include_join_key,
									  const AttrNumber *join_key_attnums,
									  int njoin_key_attnums,
									  int njoin_parents);
static void graphql_append_value_shape(StringInfo buf, GraphQLValue *value);
static int graphql_add_runtime_param(GraphQLParamBuildState *state,
									 Oid type_id,
									 Datum value,
									 bool isnull);
static Param *graphql_make_param(GraphQLParamBuildState *state,
								 Oid type_id,
								 Datum value,
								 bool isnull);
static ParamListInfo graphql_build_param_list(GraphQLParamBuildState *state);
static Node *build_row_filter_quals_param(ParseState *pstate,
										  const GraphQLPlanNode *node,
										  ParseNamespaceItem *nsitem,
										  GraphQLParamBuildState *param_state,
										  char **error_message);
static Node *build_graphql_where_quals_param(ParseState *pstate,
											 Oid relid,
											 GraphQLValue *where_value,
											 ParseNamespaceItem *nsitem,
											 GraphQLParamBuildState *param_state,
											 char **error_message);
static Node *build_graphql_where_object_quals_param(ParseState *pstate,
													Oid relid,
													GraphQLValue *value,
													ParseNamespaceItem *nsitem,
													GraphQLParamBuildState *param_state,
													char **error_message);
static Node *build_graphql_where_logical_clause_param(ParseState *pstate,
													  Oid relid,
													  const char *operator_name,
													  GraphQLValue *value,
													  ParseNamespaceItem *nsitem,
													  GraphQLParamBuildState *param_state,
													  char **error_message);
static Node *build_graphql_where_comparison_node_param(ParseState *pstate,
													   Oid relid,
													   const char *field_name,
													   GraphQLValue *value,
													   ParseNamespaceItem *nsitem,
													   GraphQLParamBuildState *param_state,
													   char **error_message);
static Node *build_graphql_where_operator_node_param(ParseState *pstate,
													 Oid relid,
													 const char *field_name,
													 const char *operator_name,
													 GraphQLValue *value,
													 ParseNamespaceItem *nsitem,
													 GraphQLParamBuildState *param_state,
													 char **error_message);
static Node *build_row_filter_quals(ParseState *pstate,
									const GraphQLPlanNode *node,
									ParseNamespaceItem *nsitem,
									char **error_message);
static Node *build_graphql_where_quals(ParseState *pstate,
									   GraphQLValue *where_value,
									   char **error_message);
static Node *build_join_parent_quals(ParseState *pstate,
									 const GraphQLPlanNode *node,
									 ParseNamespaceItem *nsitem,
									 GraphQLExecObject **join_parents,
									 int njoin_parents,
									 GraphQLParamBuildState *param_state,
									 char **error_message);
static List *build_query_order_clause(ParseState *pstate,
									  Oid relid,
									  GraphQLValue *order_by_value,
									  List **targetlist,
									  char **error_message);
static Node *build_query_limit_clause(ParseState *pstate,
									  GraphQLValue *value,
									  GraphQLParamBuildState *param_state,
									  ParseExprKind expr_kind,
									  const char *construct_name,
									  char **error_message);
static Expr *build_attnum_equality_clause(ParseState *pstate,
										  ParseNamespaceItem *nsitem,
										  Oid relid,
										  AttrNumber attnum,
										  Datum value,
										  bool isnull,
										  char **error_message);
static Expr *build_attnum_param_clause(ParseState *pstate,
									   ParseNamespaceItem *nsitem,
									   Oid relid,
									   AttrNumber attnum,
									   Oid operator_oid,
									   Datum value,
									   bool isnull,
									   GraphQLParamBuildState *param_state,
									   char **error_message);
static char *datum_key_text(Datum value, Oid type_id, bool isnull);
static GraphQLExecFieldValue *find_exec_field(GraphQLExecObject *object,
											  AttrNumber attnum);
static GraphQLExecRelationshipValue *find_exec_relationship(GraphQLExecObject *object,
															const char *field_name);
static void sort_exec_objects_by_identity(Oid relid,
										  GraphQLExecObject **objects,
										  int nobjects,
										  MemoryContext mcxt);
static void release_exec_object_transients(GraphQLExecObject *object);
static void release_exec_object_transients_array(GraphQLExecObject **objects,
												 int nobjects);
static void append_jsonb_exec_object(JsonbInState *state,
									 GraphQLExecObject *object);
static void append_jsonb_exec_result(JsonbInState *state,
									 GraphQLExecNodeResult *result);
static void append_jsonb_field_value(JsonbInState *state,
									 GraphQLExecFieldValue *field);
static void append_jsonb_copy(JsonbInState *state, Jsonb *source);
static Jsonb *build_introspection_root_json(const GraphQLPlanNode *node,
											const GraphQLSchema *schema,
											MemoryContext mcxt,
											char **error_message);
static Jsonb *execute_aggregate_node(const GraphQLPlanNode *node,
									 MemoryContext mcxt,
									 char **error_message);
static Jsonb *execute_mutation_node(const GraphQLPlanNode *node,
									const GraphQLSchema *schema,
									MemoryContext mcxt,
									char **error_message);
static Jsonb *execute_insert_mutation(const GraphQLPlanNode *node,
									  const GraphQLSchema *schema,
									  MemoryContext mcxt,
									  char **error_message);
static Jsonb *execute_update_mutation(const GraphQLPlanNode *node,
									  const GraphQLSchema *schema,
									  MemoryContext mcxt,
									  char **error_message);
static Jsonb *execute_delete_mutation(const GraphQLPlanNode *node,
									  const GraphQLSchema *schema,
									  MemoryContext mcxt,
									  char **error_message);
static Jsonb *execute_raw_dml_mutation(Node *stmt_node,
									   const GraphQLPlanNode *node,
									   const GraphQLSchema *schema,
									   GraphQLExecObject ***out_objects,
									   int *out_nobjects,
									   uint64 *out_affected_rows,
									   MemoryContext mcxt,
									   char **error_message);
static RangeVar *make_relation_rangevar(Oid relid, MemoryContext mcxt);
static ReturningClause *build_mutation_returning_clause(const GraphQLPlanNode *node,
														MemoryContext mcxt);
static Node *build_graphql_raw_value_node(GraphQLValue *value,
										  MemoryContext mcxt,
										  char **error_message);
static Node *build_where_clause_from_graphql_value(GraphQLValue *value,
												   MemoryContext mcxt,
												   char **error_message);
static Node *build_where_comparison_node(const char *field_name,
										 GraphQLValue *value,
										 MemoryContext mcxt,
										 char **error_message);
static Node *build_where_object_clause(GraphQLValue *value,
									   MemoryContext mcxt,
									   char **error_message);
static Node *build_where_logical_clause(const char *operator_name,
										GraphQLValue *value,
										MemoryContext mcxt,
										char **error_message);
static Node *build_where_operator_node(const char *field_name,
									   const char *operator_name,
									   GraphQLValue *value,
									   MemoryContext mcxt,
									   char **error_message);
static ColumnRef *build_where_column_ref(const char *field_name,
										 MemoryContext mcxt);
static GraphQLObjectField *find_graphql_object_field(GraphQLValue *value,
													 const char *field_name);
static List *normalize_graphql_objects(GraphQLValue *value,
									   MemoryContext mcxt,
									   char **error_message);
static Jsonb *build_mutation_result_json(const GraphQLPlanNode *node,
										 uint64 affected_rows,
										 GraphQLExecObject **objects,
										 int nobjects,
										 MemoryContext mcxt);
static Jsonb *build_introspection_schema_json(const GraphQLSchema *schema,
											 List *selection_set,
											 MemoryContext mcxt,
											 char **error_message);
static Jsonb *build_introspection_named_type_json(const GraphQLSchema *schema,
												  const char *type_name,
												  List *selection_set,
												  MemoryContext mcxt,
												  char **error_message);
static const char *introspection_named_type_kind(const GraphQLSchema *schema,
												 const char *type_name);
static GraphQLTypeInfo *find_type_by_graphql_name(const GraphQLSchema *schema,
												  const char *type_name);
static GraphQLTypeInfo *find_type_by_relid_local(const GraphQLSchema *schema,
												 Oid relid);
static GraphQLNamedTypeInfo *find_named_type_by_graphql_name(const GraphQLSchema *schema,
															 const char *type_name);
static GraphQLInputObjectInfo *find_input_object_by_graphql_name(const GraphQLSchema *schema,
																 const char *type_name);
static bool selected_field_has_true_argument(const GraphQLField *field, const char *argument_name);
static Jsonb *build_type_reference_json(const GraphQLSchema *schema,
										const char *type_name,
										bool not_null,
										List *selection_set,
										MemoryContext mcxt);
static Jsonb *build_query_type_json(const GraphQLSchema *schema,
									List *selection_set,
									MemoryContext mcxt);
static Jsonb *build_mutation_type_json(const GraphQLSchema *schema,
									   List *selection_set,
									   MemoryContext mcxt);
static Jsonb *build_subscription_type_json(const GraphQLSchema *schema,
										   List *selection_set,
										   MemoryContext mcxt);
static Jsonb *build_field_list_json(const GraphQLSchema *schema,
									const char *type_name,
									List *selection_set,
									bool include_deprecated,
									MemoryContext mcxt);
static Jsonb *build_input_field_list_json(const GraphQLSchema *schema,
										  const char *type_name,
										  List *selection_set,
										  MemoryContext mcxt);
static Jsonb *build_enum_value_list_json(const GraphQLSchema *schema,
										 const char *type_name,
										 List *selection_set,
										 MemoryContext mcxt);
static Jsonb *build_schema_types_json(const GraphQLSchema *schema,
									  List *selection_set,
									  MemoryContext mcxt,
									  char **error_message);
static Jsonb *build_directives_json(List *selection_set, MemoryContext mcxt);
static bool is_synthetic_mutation_response_type(const GraphQLSchema *schema,
												const char *type_name,
												GraphQLTypeInfo **base_type_out);
static bool is_synthetic_aggregate_type(const GraphQLSchema *schema,
										const char *type_name,
										GraphQLTypeInfo **base_type_out);
static void jsonb_put_key(JsonbInState *state, const char *key);
static void jsonb_put_null(JsonbInState *state);
static void jsonb_put_bool(JsonbInState *state, bool value);
static void jsonb_put_string(JsonbInState *state, const char *value);
static void append_named_type_selection_object(JsonbInState *state,
											   const GraphQLSchema *schema,
											   const char *type_name,
											   List *selection_set,
											   MemoryContext mcxt);
static bool is_builtin_scalar_type_name(const char *type_name);
static void append_meta_type_field_objects(JsonbInState *state,
										   const GraphQLSchema *schema,
										   const char *type_name,
										   List *selection_set,
										   MemoryContext mcxt);
static void append_field_descriptor(JsonbInState *state,
									const GraphQLSchema *schema,
									List *selection_set,
									const char *field_name,
									const char *type_name,
									const char *description,
									bool not_null,
									MemoryContext mcxt);
static void append_input_value_descriptor(JsonbInState *state,
										  const GraphQLSchema *schema,
										  List *selection_set,
										  const char *field_name,
										  const char *type_name,
										  const char *description,
										  bool not_null,
										  const char *default_value,
										  MemoryContext mcxt);
static const char *graphql_type_description(const GraphQLSchema *schema,
											const char *type_name);
static const char *graphql_builtin_scalar_description(const char *type_name);
static const char *graphql_directive_description(const char *directive_name);
static const char *graphql_directive_arg_description(const char *directive_name,
													 const char *arg_name);
static const char *graphql_root_field_description(const char *root_type_name,
												  const char *field_name);
static const char *graphql_mutation_arg_description(const char *field_name,
													const char *arg_name);
static const char *graphql_query_arg_description(const char *field_name,
												 const char *arg_name);
static GraphQLValue *graphql_value_from_jsonb_container(JsonbContainer *container,
														MemoryContext mcxt);
static GraphQLValue *graphql_value_from_jsonb_value(JsonbValue *jbv,
													MemoryContext mcxt);
static char *graphql_value_text(GraphQLValue *value);
static bool resolve_operation_variables(const GraphQLDocument *document,
										const char *operation_name,
										GraphQLCompiledQuery *query,
										GraphQLValue *variables,
										MemoryContext mcxt,
										char **error_message);
static bool coerce_graphql_variable_value(GraphQLValue **value_ptr,
										  GraphQLTypeRef *type,
										  MemoryContext mcxt,
										  char **error_message);
static GraphQLValue *find_graphql_variable_value(GraphQLValue *variables,
												 const char *name);
static GraphQLValue *clone_graphql_value(GraphQLValue *value,
										 MemoryContext mcxt);
static bool resolve_graphql_value_variables(GraphQLValue **value_ptr,
											GraphQLValue *variables,
											MemoryContext mcxt,
											char **error_message);
static bool resolve_plan_node_variables(GraphQLPlanNode *node,
										GraphQLValue *variables,
										MemoryContext mcxt,
										char **error_message);
static GraphQLRelationshipInfo *find_relationship_by_name_local(const GraphQLTypeInfo *typeInfo,
																const char *field_name);
static bool execute_nested_insert_writes(const GraphQLPlanNode *node,
										 const GraphQLSchema *schema,
										 const GraphQLTypeInfo *typeInfo,
										 List *input_objects,
										 GraphQLExecObject **objects,
										 int nobjects,
										 MemoryContext mcxt,
										 char **error_message);
static bool execute_nested_update_delete_writes(const GraphQLSchema *schema,
												const GraphQLTypeInfo *typeInfo,
												List *input_objects,
												GraphQLExecObject **objects,
												int nobjects,
												MemoryContext mcxt,
												char **error_message);
static bool execute_delete_with_inbound_dependents(const GraphQLSchema *schema,
												   const GraphQLTypeInfo *typeInfo,
												   GraphQLValue *where_value,
												   MemoryContext mcxt,
												   char **error_message);
static bool delete_inbound_dependents_for_objects(const GraphQLSchema *schema,
												  const GraphQLTypeInfo *typeInfo,
												  GraphQLExecObject **objects,
												  int nobjects,
												  MemoryContext mcxt,
												  char **error_message);
static GraphQLColumnInfo *find_column_by_name_local(const GraphQLTypeInfo *typeInfo,
													const char *field_name);
static bool graphql_value_has_nested_operation_keys(GraphQLValue *value);
static GraphQLValue *extract_nested_insert_value(GraphQLValue *value);
static GraphQLValue *extract_nested_update_value(GraphQLValue *value);
static GraphQLValue *extract_nested_delete_value(GraphQLValue *value);
static List *build_internal_returning_columns(const GraphQLTypeInfo *typeInfo,
											  MemoryContext mcxt);
static GraphQLValue *build_nested_child_objects(const GraphQLRelationshipInfo *relationship,
												GraphQLValue *nested_value,
												GraphQLExecObject *parent_object,
												MemoryContext mcxt,
												char **error_message);
static bool inject_relationship_fk_fields(GraphQLValue *child_object,
										  const GraphQLRelationshipInfo *relationship,
										  GraphQLExecObject *parent_object,
										  MemoryContext mcxt,
										  char **error_message);
static GraphQLValue *datum_to_graphql_value(Datum value,
											Oid type_id,
											bool isnull,
											MemoryContext mcxt,
											char **error_message);
static GraphQLValue *build_relationship_parent_where(const GraphQLRelationshipInfo *relationship,
													 GraphQLExecObject *parent_object,
													 MemoryContext mcxt,
													 char **error_message);
static GraphQLValue *merge_where_values(GraphQLValue *left,
										GraphQLValue *right,
										MemoryContext mcxt);
static bool lookup_relation_identity_attnums(Oid relid,
											 AttrNumber **attnums,
											 int *nattnums,
											 MemoryContext mcxt);
static GraphQLValue *build_exec_object_identity_where(Oid relid,
													  const AttrNumber *attnums,
													  int nattnums,
													  GraphQLExecObject *object,
													  MemoryContext mcxt,
													  char **error_message);
static GraphQLValue *build_identity_where_value(Oid relid,
												const AttrNumber *attnums,
												int nattnums,
												GraphQLExecObject **objects,
												int nobjects,
												MemoryContext mcxt,
												char **error_message);
static bool refresh_relationship_payloads(const GraphQLPlanNode *node,
										  GraphQLExecObject **objects,
										  int nobjects,
										  MemoryContext mcxt,
										  char **error_message);
static GraphQLExecObject **fetch_mutation_target_rows(const GraphQLPlanNode *node,
													  const GraphQLTypeInfo *typeInfo,
													  bool include_response_children,
													  int *nobjects,
													  MemoryContext mcxt,
													  char **error_message);
static GraphQLExecObject **refetch_inserted_rows(const GraphQLPlanNode *node,
												 const GraphQLTypeInfo *typeInfo,
												 GraphQLExecObject **seed_objects,
												 int nseed_objects,
												 int *nobjects,
												 MemoryContext mcxt,
												 char **error_message);
static void
graphql_append_value_shape(StringInfo buf, GraphQLValue *value)
{
	ListCell   *lc;

	if (value == NULL)
	{
		appendStringInfoString(buf, "null");
		return;
	}

	switch (value->kind)
	{
		case GRAPHQL_VALUE_NULL:
			appendStringInfoString(buf, "N");
			break;
		case GRAPHQL_VALUE_INT:
			appendStringInfoString(buf, "I");
			break;
		case GRAPHQL_VALUE_FLOAT:
			appendStringInfoString(buf, "F");
			break;
		case GRAPHQL_VALUE_STRING:
			appendStringInfoString(buf, "S");
			break;
		case GRAPHQL_VALUE_BOOL:
			appendStringInfoString(buf, "B");
			break;
		case GRAPHQL_VALUE_ENUM:
			appendStringInfoString(buf, "E");
			break;
		case GRAPHQL_VALUE_VARIABLE:
			appendStringInfo(buf, "V:%s", value->string_value ? value->string_value : "");
			break;
		case GRAPHQL_VALUE_LIST:
			appendStringInfoChar(buf, '[');
			foreach(lc, value->items)
			{
				graphql_append_value_shape(buf, lfirst(lc));
				appendStringInfoChar(buf, ',');
			}
			appendStringInfoChar(buf, ']');
			break;
		case GRAPHQL_VALUE_OBJECT:
			appendStringInfoChar(buf, '{');
			foreach(lc, value->items)
			{
				GraphQLObjectField *field = lfirst(lc);

				appendStringInfo(buf, "%s=", field->name);
				graphql_append_value_shape(buf, field->value);
				appendStringInfoChar(buf, ';');
			}
			appendStringInfoChar(buf, '}');
			break;
	}
}

static void
graphql_append_plan_shape(StringInfo buf,
						  const GraphQLPlanNode *node,
						  bool include_join_key,
						  const AttrNumber *join_key_attnums,
						  int njoin_key_attnums,
						  int njoin_parents)
{
	ListCell   *lc;
	int			i;

	appendStringInfo(buf, "k=%d|r=%u|jk=%d|np=%d|",
					 (int) node->kind, node->relid, include_join_key, njoin_parents);
	if (node->row_filter != NULL)
		appendStringInfo(buf, "rf=%s|", node->row_filter);
	if (node->mutation_where != NULL)
	{
		appendStringInfoString(buf, "mw=");
		graphql_append_value_shape(buf, node->mutation_where);
		appendStringInfoChar(buf, '|');
	}
	if (node->query_order_by != NULL)
	{
		appendStringInfoString(buf, "ob=");
		graphql_append_value_shape(buf, node->query_order_by);
		appendStringInfoChar(buf, '|');
	}
	if (node->query_limit != NULL)
	{
		appendStringInfoString(buf, "lim=");
		graphql_append_value_shape(buf, node->query_limit);
		appendStringInfoChar(buf, '|');
	}
	if (node->query_offset != NULL)
	{
		appendStringInfoString(buf, "off=");
		graphql_append_value_shape(buf, node->query_offset);
		appendStringInfoChar(buf, '|');
	}
	for (i = 0; i < njoin_key_attnums; i++)
		appendStringInfo(buf, "jka=%d,", join_key_attnums[i]);
	for (i = 0; i < node->nkeys; i++)
		appendStringInfo(buf, "sk=%d/tk=%d,", node->source_keys[i], node->target_keys[i]);
	foreach(lc, node->children)
	{
		GraphQLPlanNode *child = lfirst(lc);

		appendStringInfo(buf, "c(%d,%s,%d,%d)", (int) child->kind,
						 child->response_name ? child->response_name : "",
						 child->attnum, child->is_array);
	}
}

static int
graphql_add_runtime_param(GraphQLParamBuildState *state,
						  Oid type_id,
						  Datum value,
						  bool isnull)
{
	GraphQLRuntimeParam *param;

	if (state->nparams >= state->capacity)
	{
		state->capacity = (state->capacity == 0) ? 8 : state->capacity * 2;
		state->params = (GraphQLRuntimeParam *)
			(state->params == NULL
			 ? MemoryContextAllocZero(state->mcxt, sizeof(GraphQLRuntimeParam) * state->capacity)
			 : repalloc0_array(state->params, GraphQLRuntimeParam, state->nparams, state->capacity));
	}

	param = &state->params[state->nparams];
	param->type_id = type_id;
	param->isnull = isnull;
	param->typbyval = get_typbyval(type_id);
	param->typlen = get_typlen(type_id);
	param->value = isnull ? (Datum) 0 : datumCopy(value, param->typbyval, param->typlen);
	state->nparams++;
	return state->nparams;
}

static Param *
graphql_make_param(GraphQLParamBuildState *state,
				   Oid type_id,
				   Datum value,
				   bool isnull)
{
	Param	   *param = makeNode(Param);

	param->paramkind = PARAM_EXTERN;
	param->paramid = graphql_add_runtime_param(state, type_id, value, isnull);
	param->paramtype = type_id;
	param->paramtypmod = -1;
	param->paramcollid = get_typcollation(type_id);
	param->location = -1;
	return param;
}

static ParamListInfo
graphql_build_param_list(GraphQLParamBuildState *state)
{
	ParamListInfo paramLI;
	int			i;

	if (state->nparams == 0)
		return NULL;

	paramLI = makeParamList(state->nparams);
	for (i = 0; i < state->nparams; i++)
	{
		ParamExternData *prm = &paramLI->params[i];

		prm->ptype = state->params[i].type_id;
		prm->pflags = 0;
		prm->isnull = state->params[i].isnull;
		prm->value = state->params[i].isnull ? (Datum) 0 :
			datumCopy(state->params[i].value,
					  state->params[i].typbyval,
					  state->params[i].typlen);
	}
	return paramLI;
}

static void
graphql_exec_ensure_caches(uint64 schema_generation)
{
	HASHCTL		ctl;

	if (GraphQLExecCacheContext != NULL &&
		GraphQLExecCacheGeneration == schema_generation)
		return;

	if (GraphQLExecCacheContext != NULL)
		MemoryContextDelete(GraphQLExecCacheContext);

	GraphQLExecCacheContext = AllocSetContextCreate(TopMemoryContext,
													"GraphQL execution caches",
													ALLOCSET_DEFAULT_SIZES);
	GraphQLExecCacheGeneration = schema_generation;

	memset(&ctl, 0, sizeof(ctl));
	ctl.keysize = sizeof(GraphQLCompileCacheKey);
	ctl.entrysize = sizeof(GraphQLCompileCacheEntry);
	ctl.hcxt = GraphQLExecCacheContext;
	GraphQLCompileCacheHash = hash_create("GraphQL compile cache",
										  256,
										  &ctl,
										  HASH_ELEM | HASH_BLOBS | HASH_CONTEXT);

	memset(&ctl, 0, sizeof(ctl));
	ctl.keysize = sizeof(GraphQLResponseCacheKey);
	ctl.entrysize = sizeof(GraphQLResponseCacheEntry);
	ctl.hcxt = GraphQLExecCacheContext;
	GraphQLResponseCacheHash = hash_create("GraphQL response cache",
										   256,
										   &ctl,
										   HASH_ELEM | HASH_BLOBS | HASH_CONTEXT);

	memset(&ctl, 0, sizeof(ctl));
	ctl.keysize = sizeof(GraphQLReadPlanCacheKey);
	ctl.entrysize = sizeof(GraphQLReadPlanCacheEntry);
	ctl.hcxt = GraphQLExecCacheContext;
	GraphQLReadPlanCacheHash = hash_create("GraphQL read plan cache",
										   256,
										   &ctl,
										   HASH_ELEM | HASH_BLOBS | HASH_CONTEXT);
}

static uint32
graphql_exec_hash_text(const char *value)
{
	if (value == NULL)
		return 0;
	return DatumGetUInt32(hash_any((const unsigned char *) value, strlen(value)));
}

static GraphQLCompileCacheEntry *
graphql_compile_cache_lookup(Oid roleid,
							 uint64 schema_generation,
							 const char *query_text,
							 const char *operation_name)
{
	GraphQLCompileCacheKey key;
	GraphQLCompileCacheEntry *entry;

	graphql_exec_ensure_caches(schema_generation);
	memset(&key, 0, sizeof(key));
	key.roleid = roleid;
	key.schema_generation = schema_generation;
	key.query_hash = graphql_exec_hash_text(query_text);
	key.operation_hash = graphql_exec_hash_text(operation_name);

	entry = hash_search(GraphQLCompileCacheHash, &key, HASH_FIND, NULL);
	if (entry == NULL)
		return NULL;
	if (strcmp(entry->query_text, query_text) != 0)
		return NULL;
	if (((entry->operation_name == NULL) != (operation_name == NULL)) ||
		(entry->operation_name != NULL &&
		 strcmp(entry->operation_name, operation_name) != 0))
		return NULL;
	return entry;
}

static GraphQLCompileCacheEntry *
graphql_compile_cache_store(Oid roleid,
							uint64 schema_generation,
							const char *query_text,
							const char *operation_name,
							GraphQLDocument *document,
							GraphQLCompiledQuery *compiled)
{
	GraphQLCompileCacheKey key;
	GraphQLCompileCacheEntry *entry;
	bool		found;
	char	   *cache_error = NULL;

	graphql_exec_ensure_caches(schema_generation);
	memset(&key, 0, sizeof(key));
	key.roleid = roleid;
	key.schema_generation = schema_generation;
	key.query_hash = graphql_exec_hash_text(query_text);
	key.operation_hash = graphql_exec_hash_text(operation_name);

	entry = hash_search(GraphQLCompileCacheHash, &key, HASH_ENTER, &found);
	if (!found)
		memset(entry, 0, sizeof(*entry));
	entry->key = key;
	entry->query_text = MemoryContextStrdup(GraphQLExecCacheContext, query_text);
	entry->operation_name = (operation_name != NULL)
		? MemoryContextStrdup(GraphQLExecCacheContext, operation_name)
		: NULL;
	entry->document = GraphQLParseDocument(query_text, GraphQLExecCacheContext,
										   &cache_error);
	if (entry->document == NULL)
		elog(WARNING, "graphql compile cache parse failed: %s",
			 (cache_error != NULL) ? cache_error : "unknown error");
	entry->compiled = compiled;
	return entry;
}

static GraphQLResponseCacheEntry *
graphql_response_cache_lookup(Oid roleid,
							  uint64 schema_generation,
							  const char *query_text,
							  const char *operation_name)
{
	GraphQLResponseCacheKey key;
	GraphQLResponseCacheEntry *entry;

	graphql_exec_ensure_caches(schema_generation);
	memset(&key, 0, sizeof(key));
	key.roleid = roleid;
	key.schema_generation = schema_generation;
	key.query_hash = graphql_exec_hash_text(query_text);
	key.operation_hash = graphql_exec_hash_text(operation_name);

	entry = hash_search(GraphQLResponseCacheHash, &key, HASH_FIND, NULL);
	if (entry == NULL)
		return NULL;
	if (strcmp(entry->query_text, query_text) != 0)
		return NULL;
	if (((entry->operation_name == NULL) != (operation_name == NULL)) ||
		(entry->operation_name != NULL &&
		 strcmp(entry->operation_name, operation_name) != 0))
		return NULL;
	return entry;
}

static void
graphql_response_cache_store(Oid roleid,
							 uint64 schema_generation,
							 const char *query_text,
							 const char *operation_name,
							 Jsonb *result)
{
	GraphQLResponseCacheKey key;
	GraphQLResponseCacheEntry *entry;
	bool		found;

	graphql_exec_ensure_caches(schema_generation);
	memset(&key, 0, sizeof(key));
	key.roleid = roleid;
	key.schema_generation = schema_generation;
	key.query_hash = graphql_exec_hash_text(query_text);
	key.operation_hash = graphql_exec_hash_text(operation_name);

	entry = hash_search(GraphQLResponseCacheHash, &key, HASH_ENTER, &found);
	if (!found)
		memset(entry, 0, sizeof(*entry));
	entry->key = key;
	entry->query_text = MemoryContextStrdup(GraphQLExecCacheContext, query_text);
	entry->operation_name = (operation_name != NULL)
		? MemoryContextStrdup(GraphQLExecCacheContext, operation_name)
		: NULL;
	entry->result = graphql_copy_jsonb(result, GraphQLExecCacheContext);
}

static GraphQLReadPlanCacheEntry *
graphql_read_plan_cache_lookup(Oid roleid,
							   uint64 schema_generation,
							   const char *shape_text)
{
	GraphQLReadPlanCacheKey key;
	GraphQLReadPlanCacheEntry *entry;

	graphql_exec_ensure_caches(schema_generation);
	memset(&key, 0, sizeof(key));
	key.roleid = roleid;
	key.schema_generation = schema_generation;
	key.shape_hash = graphql_exec_hash_text(shape_text);

	entry = hash_search(GraphQLReadPlanCacheHash, &key, HASH_FIND, NULL);
	if (entry == NULL)
		return NULL;
	if (strcmp(entry->shape_text, shape_text) != 0)
		return NULL;
	return entry;
}

static GraphQLReadPlanCacheEntry *
graphql_read_plan_cache_store(Oid roleid,
							  uint64 schema_generation,
							  const char *shape_text,
							  CachedPlanSource *plansource)
{
	GraphQLReadPlanCacheKey key;
	GraphQLReadPlanCacheEntry *entry;
	bool		found;

	graphql_exec_ensure_caches(schema_generation);
	memset(&key, 0, sizeof(key));
	key.roleid = roleid;
	key.schema_generation = schema_generation;
	key.shape_hash = graphql_exec_hash_text(shape_text);

	entry = hash_search(GraphQLReadPlanCacheHash, &key, HASH_ENTER, &found);
	if (!found)
		memset(entry, 0, sizeof(*entry));
	entry->key = key;
	entry->shape_text = MemoryContextStrdup(GraphQLExecCacheContext, shape_text);
	entry->plansource = plansource;
	return entry;
}

static Jsonb *
graphql_copy_jsonb(Jsonb *source, MemoryContext mcxt)
{
	Jsonb	   *copy;
	Size		size;

	size = VARSIZE_ANY(source);
	copy = (Jsonb *) MemoryContextAlloc(mcxt, size);
	memcpy(copy, source, size);
	return copy;
}

static GraphQLCompiledQuery *
clone_compiled_query(const GraphQLCompiledQuery *source, MemoryContext mcxt)
{
	GraphQLCompiledQuery *copy;
	ListCell   *lc;

	copy = MemoryContextAllocZero(mcxt, sizeof(GraphQLCompiledQuery));
	copy->mcxt = mcxt;
	copy->operation_type = source->operation_type;
	copy->operation_name = (source->operation_name != NULL)
		? MemoryContextStrdup(mcxt, source->operation_name)
		: NULL;
	copy->schema = source->schema;

	foreach(lc, source->roots)
		copy->roots = lappend(copy->roots, clone_plan_node(lfirst(lc), mcxt));

	return copy;
}

static GraphQLPlanNode *
clone_plan_node(const GraphQLPlanNode *source, MemoryContext mcxt)
{
	GraphQLPlanNode *copy;
	ListCell   *lc;

	copy = MemoryContextAllocZero(mcxt, sizeof(GraphQLPlanNode));
	memcpy(copy, source, sizeof(GraphQLPlanNode));
	copy->field_name = (source->field_name != NULL)
		? MemoryContextStrdup(mcxt, source->field_name)
		: NULL;
	copy->response_name = (source->response_name != NULL)
		? MemoryContextStrdup(mcxt, source->response_name)
		: NULL;
	copy->type_name = (source->type_name != NULL)
		? MemoryContextStrdup(mcxt, source->type_name)
		: NULL;
	copy->row_filter = (source->row_filter != NULL)
		? MemoryContextStrdup(mcxt, source->row_filter)
		: NULL;
	copy->arguments = clone_argument_list(source->arguments, mcxt);
	copy->mutation_objects = clone_graphql_value(source->mutation_objects, mcxt);
	copy->mutation_where = clone_graphql_value(source->mutation_where, mcxt);
	copy->mutation_set = clone_graphql_value(source->mutation_set, mcxt);
	copy->query_order_by = clone_graphql_value(source->query_order_by, mcxt);
	copy->query_limit = clone_graphql_value(source->query_limit, mcxt);
	copy->query_offset = clone_graphql_value(source->query_offset, mcxt);
	copy->children = NIL;
	copy->introspection_fields = source->introspection_fields;

	foreach(lc, source->children)
		copy->children = lappend(copy->children, clone_plan_node(lfirst(lc), mcxt));

	return copy;
}

static List *
clone_argument_list(List *arguments, MemoryContext mcxt)
{
	List	   *copy = NIL;
	ListCell   *lc;

	foreach(lc, arguments)
	{
		GraphQLArgument *arg = lfirst(lc);
		GraphQLArgument *arg_copy = MemoryContextAllocZero(mcxt, sizeof(GraphQLArgument));

		arg_copy->name = MemoryContextStrdup(mcxt, arg->name);
		arg_copy->value = clone_graphql_value(arg->value, mcxt);
		copy = lappend(copy, arg_copy);
	}

	return copy;
}

Jsonb *
GraphQLExecuteRequest(const char *query_text,
					 const char *operation_name,
					 const char *variables_json,
					 Oid roleid,
					 MemoryContext mcxt,
					 char **error_message)
{
	MemoryContext query_mcxt;
	MemoryContext oldcxt;
	GraphQLSchema *schema;
	GraphQLDocument *document;
	GraphQLCompiledQuery *query;
	GraphQLCompileCacheEntry *compile_entry = NULL;
	GraphQLValue *variables = NULL;
	Jsonb	   *result;
	GraphQLResponseCacheEntry *response_entry = NULL;
	char	   *local_error = NULL;
	bool		compile_cache_hit = false;
	bool		response_cacheable = false;
	int64		top_level_rows = 0;
	instr_time	total_start;
	instr_time	execute_start;
	instr_time	execute_elapsed;
	instr_time	total_elapsed;

	Assert(query_text != NULL);
	Assert(mcxt != NULL);

	INSTR_TIME_SET_CURRENT(total_start);
	INSTR_TIME_SET_ZERO(execute_elapsed);

	query_mcxt = AllocSetContextCreate(CurrentMemoryContext,
									   "GraphQL query context",
									   ALLOCSET_DEFAULT_SIZES);
	oldcxt = MemoryContextSwitchTo(query_mcxt);

	AcceptInvalidationMessages();
	InvalidateCatalogSnapshot();
	schema = GetGraphQLSchemaSnapshot(roleid);
	graphql_exec_ensure_caches(schema->generation);

	compile_entry = graphql_compile_cache_lookup(roleid, schema->generation,
												 query_text, operation_name);
	if (compile_entry != NULL)
	{
		GraphQLCompileCacheHits++;
		compile_cache_hit = true;
		document = compile_entry->document;
		query = clone_compiled_query(compile_entry->compiled, query_mcxt);
	}
	else
	{
		GraphQLCompileCacheMisses++;
		document = GraphQLParseDocument(query_text, query_mcxt, &local_error);
		if (document == NULL)
		{
			MemoryContextSwitchTo(oldcxt);
			if (error_message != NULL && local_error != NULL)
				*error_message = MemoryContextStrdup(mcxt, local_error);
			MemoryContextDelete(query_mcxt);
			return NULL;
		}

		query = GraphQLCompileDocument(schema, roleid, document, operation_name,
									   query_mcxt, &local_error);
		if (query == NULL)
		{
			MemoryContextSwitchTo(oldcxt);
			if (error_message != NULL && local_error != NULL)
				*error_message = MemoryContextStrdup(mcxt, local_error);
			MemoryContextDelete(query_mcxt);
			return NULL;
		}

		(void) graphql_compile_cache_store(roleid, schema->generation,
										   query_text, operation_name,
										   document,
										   clone_compiled_query(query, GraphQLExecCacheContext));
	}

	if (variables_json != NULL && *variables_json != '\0')
	{
		Jsonb	   *variables_jsonb;

		variables_jsonb = DatumGetJsonbP(DirectFunctionCall1(jsonb_in,
															 CStringGetDatum(variables_json)));
		variables = graphql_value_from_jsonb_container(&variables_jsonb->root,
													   query_mcxt);
		if (variables == NULL || variables->kind != GRAPHQL_VALUE_OBJECT)
		{
			MemoryContextSwitchTo(oldcxt);
			if (error_message != NULL)
				*error_message = MemoryContextStrdup(mcxt,
													 "GraphQL execution error: variables payload must be a JSON object");
			MemoryContextDelete(query_mcxt);
			return NULL;
		}
	}

	if (!resolve_operation_variables(document, operation_name, query, variables,
									 query_mcxt, &local_error))
	{
		MemoryContextSwitchTo(oldcxt);
		if (error_message != NULL && local_error != NULL)
			*error_message = MemoryContextStrdup(mcxt, local_error);
		MemoryContextDelete(query_mcxt);
		return NULL;
	}

	response_cacheable = GraphQLResponseCacheEnabled &&
		(variables_json == NULL || *variables_json == '\0') &&
		graphql_query_is_response_cacheable(query);
	if (response_cacheable)
	{
		response_entry = graphql_response_cache_lookup(roleid, schema->generation,
													   query_text, operation_name);
		if (response_entry != NULL)
		{
			GraphQLResponseCacheHits++;
			result = graphql_copy_jsonb(response_entry->result, mcxt);
			MemoryContextSwitchTo(oldcxt);
			if (GraphQLLogPerfStats)
			{
				INSTR_TIME_SET_CURRENT(total_elapsed);
				INSTR_TIME_SUBTRACT(total_elapsed, total_start);
				ereport(LOG,
						(errmsg("graphql perf response_cache=hit compile_cache=%s execute_ms=0.000 total_ms=%.3f cache_hits=%llu/%llu response_hits=%llu/%llu",
								compile_cache_hit ? "hit" : "miss",
								INSTR_TIME_GET_MILLISEC(total_elapsed),
								(unsigned long long) GraphQLCompileCacheHits,
								(unsigned long long) GraphQLCompileCacheMisses,
								(unsigned long long) GraphQLResponseCacheHits,
								(unsigned long long) GraphQLResponseCacheMisses)));
			}
			if (error_message != NULL)
				*error_message = NULL;
			MemoryContextDelete(query_mcxt);
			return result;
		}
		GraphQLResponseCacheMisses++;
	}

	INSTR_TIME_SET_CURRENT(execute_start);
	result = graphql_execute_compiled_query_internal(query, mcxt, &top_level_rows,
													 &local_error);
	INSTR_TIME_SET_CURRENT(execute_elapsed);
	INSTR_TIME_SUBTRACT(execute_elapsed, execute_start);
	MemoryContextSwitchTo(oldcxt);
	if (result == NULL)
	{
		if (error_message != NULL && local_error != NULL)
			*error_message = MemoryContextStrdup(mcxt, local_error);
		MemoryContextDelete(query_mcxt);
		return NULL;
	}

	if (response_cacheable &&
		graphql_result_fits_response_cache(result, top_level_rows))
		graphql_response_cache_store(roleid, schema->generation, query_text,
									 operation_name, result);

	if (GraphQLLogPerfStats)
	{
		INSTR_TIME_SET_CURRENT(total_elapsed);
		INSTR_TIME_SUBTRACT(total_elapsed, total_start);
		ereport(LOG,
				(errmsg("graphql perf response_cache=disabled compile_cache=%s execute_ms=%.3f total_ms=%.3f cache_hits=%llu/%llu response_hits=%llu/%llu",
						compile_cache_hit ? "hit" : "miss",
						INSTR_TIME_GET_MILLISEC(execute_elapsed),
						INSTR_TIME_GET_MILLISEC(total_elapsed),
						(unsigned long long) GraphQLCompileCacheHits,
						(unsigned long long) GraphQLCompileCacheMisses,
						(unsigned long long) GraphQLResponseCacheHits,
						(unsigned long long) GraphQLResponseCacheMisses)));
	}

	if (error_message != NULL)
		*error_message = NULL;
	MemoryContextDelete(query_mcxt);
	return result;
}

static bool
graphql_query_is_response_cacheable(const GraphQLCompiledQuery *query)
{
	ListCell   *lc;

	if (query == NULL)
		return false;
	if (query->operation_type == GRAPHQL_OP_SUBSCRIPTION)
		return false;

	foreach(lc, query->roots)
	{
		GraphQLPlanNode *node = lfirst(lc);

		if (node->kind == GRAPHQL_PLAN_MUTATION_INSERT ||
			node->kind == GRAPHQL_PLAN_MUTATION_UPDATE ||
			node->kind == GRAPHQL_PLAN_MUTATION_DELETE)
			return false;
	}

	return true;
}

static bool
graphql_result_fits_response_cache(Jsonb *result, int64 top_level_rows)
{
	Size		result_bytes;

	if (result == NULL)
		return false;
	if (GraphQLResponseCacheMaxRows > 0 &&
		top_level_rows > GraphQLResponseCacheMaxRows)
		return false;

	result_bytes = VARSIZE_ANY(result);
	if (GraphQLResponseCacheMaxBytes > 0 &&
		result_bytes > (Size) GraphQLResponseCacheMaxBytes)
		return false;

	return true;
}

Jsonb *
GraphQLExecuteQueryText(const char *query_text,
						Oid roleid,
						MemoryContext mcxt,
						char **error_message)
{
	return GraphQLExecuteRequest(query_text, NULL, NULL, roleid, mcxt,
								 error_message);
}

Jsonb *
GraphQLExecuteCompiledQuery(const GraphQLCompiledQuery *query,
							MemoryContext mcxt,
							char **error_message)
{
	return graphql_execute_compiled_query_internal(query, mcxt, NULL,
												   error_message);
}

static Jsonb *
graphql_execute_compiled_query_internal(const GraphQLCompiledQuery *query,
										 MemoryContext mcxt,
										 int64 *top_level_rows,
										 char **error_message)
{
	JsonbInState state;
	ListCell   *lc;

	Assert(query != NULL);
	Assert(mcxt != NULL);
	if (top_level_rows != NULL)
		*top_level_rows = 0;

	memset(&state, 0, sizeof(state));
	state.outcontext = mcxt;

	pushJsonbValue(&state, WJB_BEGIN_OBJECT, NULL);

	foreach(lc, query->roots)
	{
		GraphQLPlanNode *node = lfirst(lc);
		GraphQLExecNodeResult *result = execute_root_node(node, query->schema,
														  mcxt, error_message);
		JsonbValue	key;

		if (result == NULL)
			return NULL;

		key.type = jbvString;
		key.val.string.val = result->field_name;
		key.val.string.len = strlen(result->field_name);
		pushJsonbValue(&state, WJB_KEY, &key);
		append_jsonb_exec_result(&state, result);
		if (top_level_rows != NULL)
		{
			if (result->is_array)
				*top_level_rows += result->nobjects;
			else
				*top_level_rows += 1;
		}
	}

	pushJsonbValue(&state, WJB_END_OBJECT, NULL);

	if (error_message != NULL)
		*error_message = NULL;
	return JsonbValueToJsonb(state.result);
}

static GraphQLExecNodeResult *
execute_root_node(const GraphQLPlanNode *node,
				  const GraphQLSchema *schema,
				  MemoryContext mcxt,
				  char **error_message)
{
	GraphQLExecNodeResult *result;

	result = MemoryContextAllocZero(mcxt, sizeof(GraphQLExecNodeResult));
	result->field_name = MemoryContextStrdup(mcxt, node->response_name);

	if (node->kind == GRAPHQL_PLAN_MUTATION_INSERT ||
		node->kind == GRAPHQL_PLAN_MUTATION_UPDATE ||
		node->kind == GRAPHQL_PLAN_MUTATION_DELETE)
	{
		result->is_array = false;
		result->is_json_value = true;
		result->json_value = execute_mutation_node(node, schema, mcxt, error_message);
		if (result->json_value == NULL && error_message != NULL && *error_message != NULL)
			return NULL;
		return result;
	}

	if (node->kind == GRAPHQL_PLAN_INTROSPECTION_SCHEMA ||
		node->kind == GRAPHQL_PLAN_INTROSPECTION_TYPE)
	{
		result->is_array = false;
		result->is_json_value = true;
		result->json_value = build_introspection_root_json(node, schema, mcxt,
														   error_message);
		if (result->json_value == NULL && error_message != NULL && *error_message != NULL)
			return NULL;
		return result;
	}

	if (node->kind == GRAPHQL_PLAN_AGGREGATE)
	{
		result->is_array = false;
		result->is_json_value = true;
		result->json_value = execute_aggregate_node(node, mcxt, error_message);
		if (result->json_value == NULL && error_message != NULL && *error_message != NULL)
			return NULL;
		return result;
	}

	result->is_array = true;
	result->objects = execute_node_rows_planned(node, &result->nobjects,
												false, NULL, 0, NULL, 0,
												mcxt, error_message);
	if (result->objects == NULL && result->nobjects == 0 &&
		error_message != NULL && *error_message != NULL)
		return NULL;
	return result;
}

static Jsonb *
execute_aggregate_node(const GraphQLPlanNode *node,
					   MemoryContext mcxt,
					   char **error_message)
{
	int			nobjects = 0;
	JsonbInState state;
	ListCell   *lc;

	(void) execute_node_rows_planned(node, &nobjects, false, NULL, 0, NULL, 0,
									 mcxt, error_message);
	if (error_message != NULL && *error_message != NULL)
		return NULL;

	memset(&state, 0, sizeof(state));
	state.outcontext = mcxt;
	pushJsonbValue(&state, WJB_BEGIN_OBJECT, NULL);
	foreach(lc, node->introspection_fields)
	{
		GraphQLField *field = lfirst(lc);

		jsonb_put_key(&state, field->alias ? field->alias : field->name);
		if (strcmp(field->name, "count") == 0)
		{
			JsonbValue numv;

			numv.type = jbvNumeric;
			numv.val.numeric = DatumGetNumeric(DirectFunctionCall1(int8_numeric,
																 Int64GetDatum((int64) nobjects)));
			pushJsonbValue(&state, WJB_VALUE, &numv);
		}
		else
			jsonb_put_null(&state);
	}
	pushJsonbValue(&state, WJB_END_OBJECT, NULL);
	return JsonbValueToJsonb(state.result);
}

static GraphQLExecObject **
execute_node_rows_planned(const GraphQLPlanNode *node,
						  int *nobjects,
						  bool include_join_key,
						  const AttrNumber *join_key_attnums,
						  int njoin_key_attnums,
						  GraphQLExecObject **join_parents,
						  int njoin_parents,
						  MemoryContext mcxt,
						  char **error_message)
{
	GraphQLProjection projection;
	Relation	rel;
	ParseState *pstate;
	ParseNamespaceItem *nsitem;
	Query	   *query;
	List	   *rewritten;
	CachedPlanSource *plansource = NULL;
	CachedPlan   *cplan = NULL;
	PlannedStmt *planned;
	QueryDesc   *query_desc;
	DestReceiver *dest;
	Tuplestorestate *tstore;
	TupleTableSlot *slot;
	GraphQLExecObject **objects = NULL;
	int			capacity = 0;
	int			resno = 1;
	Node	   *quals = NULL;
	ListCell   *lc;
	GraphQLParamBuildState param_state;
	ParamListInfo paramLI = NULL;
	GraphQLReadPlanCacheEntry *plan_entry = NULL;
	StringInfoData shape_buf;

	*nobjects = 0;
	projection.columns = NULL;
	projection.ncolumns = 0;
	projection.capacity = 0;
	memset(&param_state, 0, sizeof(param_state));
	param_state.mcxt = mcxt;
	initStringInfo(&shape_buf);
	graphql_append_plan_shape(&shape_buf, node, include_join_key,
							  join_key_attnums, njoin_key_attnums,
							  njoin_parents);
	build_projection(node, include_join_key, join_key_attnums, njoin_key_attnums,
					 &projection, mcxt);
	if (projection.ncolumns == 0)
	{
		if (error_message != NULL)
			*error_message = psprintf("GraphQL execution error: relation \"%s\" has no projected columns",
									  get_rel_name(node->relid));
		return NULL;
	}

	rel = table_open(node->relid, AccessShareLock);
	pstate = make_parsestate(NULL);
	pstate->p_sourcetext = "graphql";

	nsitem = addRangeTableEntryForRelation(pstate, rel, AccessShareLock,
										   NULL, false, true);
	addNSItemToQuery(pstate, nsitem, true, true, true);

	query = makeNode(Query);
	query->commandType = CMD_SELECT;
	query->canSetTag = true;

	for (int field_idx = 0; field_idx < projection.ncolumns; field_idx++)
	{
		GraphQLProjectionColumn *column = &projection.columns[field_idx];
		Var		   *var;

		var = makeVar(nsitem->p_rtindex,
					  column->attnum,
					  column->type_id,
					  -1,
					  get_typcollation(column->type_id),
					  0);
		markVarForSelectPriv(pstate, var);
			query->targetList = lappend(query->targetList,
									makeTargetEntry((Expr *) var,
													(AttrNumber) resno++,
													column->response_name,
													false));
	}

	if (node->row_filter != NULL)
		quals = make_and_qual(quals,
							  build_row_filter_quals_param(pstate, node, nsitem,
														   &param_state,
														   error_message));
	if (quals == NULL && error_message != NULL && *error_message != NULL)
	{
		free_parsestate(pstate);
		table_close(rel, AccessShareLock);
		return NULL;
	}

	if (node->mutation_where != NULL)
		quals = make_and_qual(quals,
							  build_graphql_where_quals_param(pstate,
															  node->relid,
															  node->mutation_where,
															  nsitem,
															  &param_state,
															  error_message));
	if (quals == NULL && error_message != NULL && *error_message != NULL)
	{
		free_parsestate(pstate);
		table_close(rel, AccessShareLock);
		return NULL;
	}

	if (join_parents != NULL && njoin_parents > 0)
		quals = make_and_qual(quals,
							  build_join_parent_quals(pstate, node, nsitem,
													  join_parents, njoin_parents,
													  &param_state,
													  error_message));
	if (quals == NULL && error_message != NULL && *error_message != NULL)
	{
		free_parsestate(pstate);
		table_close(rel, AccessShareLock);
		return NULL;
	}

	query->rtable = pstate->p_rtable;
	query->rteperminfos = pstate->p_rteperminfos;
	query->jointree = makeFromExpr(pstate->p_joinlist, quals);
	query->hasSubLinks = pstate->p_hasSubLinks;
	query->hasWindowFuncs = pstate->p_hasWindowFuncs;
	query->hasTargetSRFs = pstate->p_hasTargetSRFs;
	query->hasAggs = pstate->p_hasAggs;
	if (node->query_order_by != NULL)
		query->sortClause = build_query_order_clause(pstate, node->relid,
													 node->query_order_by,
													 &query->targetList,
													 error_message);
	if (query->sortClause == NIL && node->query_order_by != NULL &&
		error_message != NULL && *error_message != NULL)
	{
		free_parsestate(pstate);
		table_close(rel, AccessShareLock);
		return NULL;
	}
	if (node->query_offset != NULL)
		query->limitOffset = build_query_limit_clause(pstate, node->query_offset,
													  &param_state,
													  EXPR_KIND_OFFSET,
													  "OFFSET",
													  error_message);
	if (node->query_offset != NULL && query->limitOffset == NULL &&
		error_message != NULL && *error_message != NULL)
	{
		free_parsestate(pstate);
		table_close(rel, AccessShareLock);
		return NULL;
	}
	if (node->query_limit != NULL)
		query->limitCount = build_query_limit_clause(pstate, node->query_limit,
													 &param_state,
													 EXPR_KIND_LIMIT,
													 "LIMIT",
													 error_message);
	if (node->query_limit != NULL && query->limitCount == NULL &&
		error_message != NULL && *error_message != NULL)
	{
		free_parsestate(pstate);
		table_close(rel, AccessShareLock);
		return NULL;
	}
	assign_query_collations(pstate, query);

	paramLI = graphql_build_param_list(&param_state);
	plan_entry = graphql_read_plan_cache_lookup(GetUserId(),
												GetGraphQLSchemaSnapshot(GetUserId())->generation,
												shape_buf.data);
	if (plan_entry != NULL)
	{
		GraphQLReadPlanCacheHits++;
		plansource = plan_entry->plansource;
	}
	else
	{
		GraphQLReadPlanCacheMisses++;
		plansource = CreateCachedPlanForQuery(query, "graphql", CMDTAG_SELECT);
		AcquireRewriteLocks(query, true, false);
		rewritten = pg_rewrite_query(query);
		if (list_length(rewritten) != 1)
		{
			if (error_message != NULL)
				*error_message = pstrdup("GraphQL execution error: rewrite produced an unsupported query shape");
			free_parsestate(pstate);
			table_close(rel, AccessShareLock);
			return NULL;
		}
		if (param_state.nparams > 0)
		{
			Oid		   *param_types = MemoryContextAlloc(plansource->context,
														sizeof(Oid) * param_state.nparams);

			for (int i = 0; i < param_state.nparams; i++)
				param_types[i] = param_state.params[i].type_id;
			CompleteCachedPlan(plansource,
							   rewritten,
							   NULL,
							   param_types,
							   param_state.nparams,
							   NULL,
							   NULL,
							   0,
							   false);
		}
		else
			CompleteCachedPlan(plansource,
							   rewritten,
							   NULL,
							   NULL,
							   0,
							   NULL,
							   NULL,
							   0,
							   false);
		SaveCachedPlan(plansource);
		(void) graphql_read_plan_cache_store(GetUserId(),
											 GetGraphQLSchemaSnapshot(GetUserId())->generation,
											 shape_buf.data,
											 plansource);
	}
	cplan = GetCachedPlan(plansource, paramLI, CurrentResourceOwner, NULL);
	planned = linitial_node(PlannedStmt, cplan->stmt_list);
	dest = CreateDestReceiver(DestTuplestore);
	tstore = tuplestore_begin_heap(false, false, work_mem);
	SetTuplestoreDestReceiverParams(dest,
									tstore,
									mcxt,
									true,
									NULL,
									NULL);
	UpdateActiveSnapshotCommandId();
	query_desc = CreateQueryDesc(planned,
								 "graphql",
								 GetActiveSnapshot(),
								 InvalidSnapshot,
								 dest,
								 paramLI,
								 NULL,
								 0);
	ExecutorStart(query_desc, 0);
	ExecutorRun(query_desc, ForwardScanDirection, 0);
	ExecutorFinish(query_desc);

	slot = MakeSingleTupleTableSlot(query_desc->tupDesc, &TTSOpsMinimalTuple);
	while (tuplestore_gettupleslot(tstore, true, false, slot))
	{
		GraphQLExecObject *object;
		int			rel_count = 0;
		int			field_idx;
		int			rel_idx;

		foreach(lc, node->children)
		{
			GraphQLPlanNode *child = lfirst(lc);

			if (child->kind == GRAPHQL_PLAN_RELATIONSHIP)
				rel_count++;
		}

		object = MemoryContextAllocZero(mcxt, sizeof(GraphQLExecObject));
		object->relid = node->relid;
		object->nfields = projection.ncolumns;
		object->fields = (projection.ncolumns > 0)
			? MemoryContextAllocZero(mcxt, sizeof(GraphQLExecFieldValue) * projection.ncolumns)
			: NULL;
		object->nrelationships = rel_count;
		object->relationships = (rel_count > 0)
			? MemoryContextAllocZero(mcxt, sizeof(GraphQLExecRelationshipValue) * rel_count)
			: NULL;

		for (field_idx = 0; field_idx < projection.ncolumns; field_idx++)
		{
			GraphQLProjectionColumn *column = &projection.columns[field_idx];
			bool		isnull;
			Datum		value;

			value = slot_getattr(slot, field_idx + 1, &isnull);

			object->fields[field_idx].attnum = column->attnum;
			object->fields[field_idx].response_name = column->response_name;
			object->fields[field_idx].type_id = column->type_id;
			object->fields[field_idx].isnull = isnull;
			object->fields[field_idx].emit = column->emit;
			if (isnull)
				object->fields[field_idx].value = (Datum) 0;
			else
				object->fields[field_idx].value = datumCopy(value,
															get_typbyval(column->type_id),
															get_typlen(column->type_id));
		}

		if (include_join_key && join_key_attnums != NULL && njoin_key_attnums > 0)
			object->join_key_text = build_object_join_key(object,
														  join_key_attnums,
														  njoin_key_attnums);

		rel_idx = 0;
		foreach(lc, node->children)
		{
			GraphQLPlanNode *child = lfirst(lc);

			if (child->kind != GRAPHQL_PLAN_RELATIONSHIP)
				continue;

			object->relationships[rel_idx].field_name =
				child->response_name;
			object->relationships[rel_idx].is_array = child->is_array;
			rel_idx++;
		}

		if (*nobjects >= capacity)
		{
			capacity = (capacity == 0) ? 8 : capacity * 2;
			objects = (GraphQLExecObject **)
				(objects == NULL
				 ? MemoryContextAlloc(mcxt, sizeof(GraphQLExecObject *) * capacity)
				 : repalloc(objects, sizeof(GraphQLExecObject *) * capacity));
		}
		objects[*nobjects] = object;
		(*nobjects)++;
		ExecClearTuple(slot);
	}

	ExecDropSingleTupleTableSlot(slot);
	dest->rDestroy(dest);
	ExecutorEnd(query_desc);
	FreeQueryDesc(query_desc);
	if (cplan != NULL)
		ReleaseCachedPlan(cplan, CurrentResourceOwner);
	tuplestore_end(tstore);
	free_parsestate(pstate);
	table_close(rel, AccessShareLock);
	if (node->query_order_by == NULL)
		sort_exec_objects_by_identity(node->relid, objects, *nobjects, mcxt);

	foreach(lc, node->children)
	{
		GraphQLPlanNode *child = lfirst(lc);

		if (child->kind == GRAPHQL_PLAN_RELATIONSHIP &&
			!hydrate_relationships(objects, *nobjects, child, mcxt, error_message))
			return NULL;
	}
	release_exec_object_transients_array(objects, *nobjects);
	return objects;
}

static Node *
build_graphql_where_quals_param(ParseState *pstate,
								Oid relid,
								GraphQLValue *where_value,
								ParseNamespaceItem *nsitem,
								GraphQLParamBuildState *param_state,
								char **error_message)
{
	if (where_value == NULL)
		return NULL;
	return build_graphql_where_object_quals_param(pstate, relid, where_value,
												  nsitem, param_state,
												  error_message);
}

static Node *
build_graphql_where_object_quals_param(ParseState *pstate,
									   Oid relid,
									   GraphQLValue *value,
									   ParseNamespaceItem *nsitem,
									   GraphQLParamBuildState *param_state,
									   char **error_message)
{
	ListCell   *lc;
	Node	   *quals = NULL;

	if (value == NULL || value->kind != GRAPHQL_VALUE_OBJECT)
	{
		if (error_message != NULL)
			*error_message = pstrdup("GraphQL execution error: where argument must be an object");
		return NULL;
	}

	foreach(lc, value->items)
	{
		GraphQLObjectField *field = lfirst(lc);
		Node	   *clause;

		if (strcmp(field->name, "_and") == 0 ||
			strcmp(field->name, "_or") == 0 ||
			strcmp(field->name, "_not") == 0)
			clause = build_graphql_where_logical_clause_param(pstate, relid,
															 field->name, field->value,
															 nsitem, param_state,
															 error_message);
		else
			clause = build_graphql_where_comparison_node_param(pstate, relid,
															   field->name, field->value,
															   nsitem, param_state,
															   error_message);
		if (clause == NULL)
			return NULL;
		quals = make_and_qual(quals, clause);
	}

	return quals;
}

static Node *
build_graphql_where_logical_clause_param(ParseState *pstate,
										 Oid relid,
										 const char *operator_name,
										 GraphQLValue *value,
										 ParseNamespaceItem *nsitem,
										 GraphQLParamBuildState *param_state,
										 char **error_message)
{
	List	   *clauses = NIL;
	ListCell   *lc;

	if (strcmp(operator_name, "_not") == 0)
	{
		Node	   *clause = build_graphql_where_object_quals_param(pstate, relid, value,
																 nsitem, param_state,
																 error_message);

		if (clause == NULL)
			return NULL;
		return (Node *) makeBoolExpr(NOT_EXPR, list_make1(clause), -1);
	}

	if (value == NULL || value->kind != GRAPHQL_VALUE_LIST)
	{
		if (error_message != NULL)
			*error_message = psprintf("GraphQL execution error: %s expects a list of objects",
									  operator_name);
		return NULL;
	}

	foreach(lc, value->items)
	{
		Node	   *clause = build_graphql_where_object_quals_param(pstate, relid,
																	 lfirst(lc), nsitem,
																	 param_state,
																	 error_message);
		if (clause == NULL)
			return NULL;
		clauses = lappend(clauses, clause);
	}

	if (clauses == NIL)
		return (Node *) makeBoolConst(strcmp(operator_name, "_and") == 0, false);
	if (strcmp(operator_name, "_and") == 0)
		return (Node *) makeBoolExpr(AND_EXPR, clauses, -1);
	return (Node *) makeBoolExpr(OR_EXPR, clauses, -1);
}

static Node *
build_graphql_where_comparison_node_param(ParseState *pstate,
										  Oid relid,
										  const char *field_name,
										  GraphQLValue *value,
										  ParseNamespaceItem *nsitem,
										  GraphQLParamBuildState *param_state,
										  char **error_message)
{
	ListCell   *lc;
	Node	   *quals = NULL;

	if (value != NULL && value->kind == GRAPHQL_VALUE_OBJECT)
	{
		foreach(lc, value->items)
		{
			GraphQLObjectField *op = lfirst(lc);
			Node	   *clause = build_graphql_where_operator_node_param(pstate, relid,
																	  field_name,
																	  op->name,
																	  op->value,
																	  nsitem,
																	  param_state,
																	  error_message);
			if (clause == NULL)
				return NULL;
			quals = make_and_qual(quals, clause);
		}
		return quals;
	}

	return build_graphql_where_operator_node_param(pstate, relid, field_name,
												   "_eq", value, nsitem,
												   param_state, error_message);
}

static Node *
build_graphql_where_operator_node_param(ParseState *pstate,
										Oid relid,
										const char *field_name,
										const char *operator_name,
										GraphQLValue *value,
										ParseNamespaceItem *nsitem,
										GraphQLParamBuildState *param_state,
										char **error_message)
{
	AttrNumber	attnum;
	Oid			type_id;
	Var		   *var;
	Node	   *rhs;
	Oid			opoid;
	List	   *or_clauses = NIL;
	ListCell   *lc;
	bool		typbyval;
	int16		typlen;
	Oid			typinput;
	Oid			typioparam;
	Datum		datum_value = (Datum) 0;
	bool		isnull = false;

	attnum = get_attnum(relid, field_name);
	if (attnum == InvalidAttrNumber)
	{
		if (error_message != NULL)
			*error_message = psprintf("GraphQL execution error: where field \"%s\" does not exist on relation \"%s\"",
									  field_name, get_rel_name(relid));
		return NULL;
	}

	type_id = get_atttype(relid, attnum);
	var = makeVar(nsitem->p_rtindex, attnum, type_id, -1,
				  get_typcollation(type_id), 0);
	markVarForSelectPriv(pstate, var);

	if (strcmp(operator_name, "_is_null") == 0)
	{
		NullTest   *nulltest;

		if (value == NULL || value->kind != GRAPHQL_VALUE_BOOL)
		{
			if (error_message != NULL)
				*error_message = psprintf("GraphQL execution error: _is_null for \"%s\" expects a boolean",
										  field_name);
			return NULL;
		}
		nulltest = makeNode(NullTest);
		nulltest->arg = (Expr *) var;
		nulltest->nulltesttype = value->bool_value ? IS_NULL : IS_NOT_NULL;
		nulltest->argisrow = false;
		nulltest->location = -1;
		return (Node *) nulltest;
	}

	if (strcmp(operator_name, "_in") == 0)
	{
		if (value == NULL || value->kind != GRAPHQL_VALUE_LIST)
		{
			if (error_message != NULL)
				*error_message = psprintf("GraphQL execution error: _in for \"%s\" expects a list",
										  field_name);
			return NULL;
		}
		foreach(lc, value->items)
		{
			Node	   *eq_clause = build_graphql_where_operator_node_param(pstate, relid,
																		 field_name, "_eq",
																		 lfirst(lc), nsitem,
																		 param_state,
																		 error_message);
			if (eq_clause == NULL)
				return NULL;
			or_clauses = lappend(or_clauses, eq_clause);
		}
		if (or_clauses == NIL)
			return (Node *) makeBoolConst(false, false);
		if (list_length(or_clauses) == 1)
			return linitial(or_clauses);
		return (Node *) makeBoolExpr(OR_EXPR, or_clauses, -1);
	}

	if (value == NULL || value->kind == GRAPHQL_VALUE_NULL)
	{
		isnull = true;
	}
	else
	{
		char	   *text = graphql_value_text(value);

		getTypeInputInfo(type_id, &typinput, &typioparam);
		datum_value = OidInputFunctionCall(typinput, text, typioparam, -1);
		typbyval = get_typbyval(type_id);
		typlen = get_typlen(type_id);
		(void) typbyval;
		(void) typlen;
	}

	if (strcmp(operator_name, "_eq") == 0)
		opoid = compatible_oper_opid(list_make1(makeString("=")), type_id, type_id, false);
	else if (strcmp(operator_name, "_neq") == 0)
		opoid = compatible_oper_opid(list_make1(makeString("<>")), type_id, type_id, false);
	else if (strcmp(operator_name, "_gt") == 0)
		opoid = compatible_oper_opid(list_make1(makeString(">")), type_id, type_id, false);
	else if (strcmp(operator_name, "_gte") == 0)
		opoid = compatible_oper_opid(list_make1(makeString(">=")), type_id, type_id, false);
	else if (strcmp(operator_name, "_lt") == 0)
		opoid = compatible_oper_opid(list_make1(makeString("<")), type_id, type_id, false);
	else if (strcmp(operator_name, "_lte") == 0)
		opoid = compatible_oper_opid(list_make1(makeString("<=")), type_id, type_id, false);
	else
	{
		if (error_message != NULL)
			*error_message = psprintf("GraphQL execution error: unsupported where operator \"%s\" on field \"%s\"",
									  operator_name, field_name);
		return NULL;
	}

	rhs = (Node *) graphql_make_param(param_state, type_id, datum_value, isnull);
	return (Node *) make_opclause(opoid, BOOLOID, false,
								  (Expr *) var, (Expr *) rhs,
								  InvalidOid, get_typcollation(type_id));
}

static Node *
build_graphql_where_quals(ParseState *pstate,
						  GraphQLValue *where_value,
						  char **error_message)
{
	Node	   *raw_quals;

	if (where_value == NULL)
		return NULL;

	raw_quals = build_where_clause_from_graphql_value(where_value,
													 CurrentMemoryContext,
													 error_message);
	if (raw_quals == NULL)
		return NULL;

	return transformWhereClause(pstate, raw_quals, EXPR_KIND_WHERE, "WHERE");
}

static bool
hydrate_relationships(GraphQLExecObject **parents, int nparents,
					  const GraphQLPlanNode *node,
					  MemoryContext mcxt,
					  char **error_message)
{
	GraphQLExecObject **children;
	GraphQLRelationshipMatchEntry *entries = NULL;
	int			nentries = 0;
	int			nchildren = 0;
	int			i;

	if (parents == NULL || nparents == 0)
		return true;

	children = execute_node_rows_planned(node, &nchildren, true,
										 node->target_keys, node->nkeys,
										 parents, nparents,
										 mcxt, error_message);
	if (children == NULL && nchildren == 0 && error_message != NULL && *error_message != NULL)
		return false;
	sort_exec_objects_by_identity(node->relid, children, nchildren, mcxt);

	entries = MemoryContextAlloc(mcxt,
								 sizeof(GraphQLRelationshipMatchEntry) * nparents);
	for (i = 0; i < nparents; i++)
	{
		GraphQLExecRelationshipValue *relationship;
		char	   *parent_key_text;

		relationship = find_exec_relationship(parents[i], node->response_name);
		if (relationship == NULL)
			continue;

		parent_key_text = build_object_join_key(parents[i], node->source_keys,
												node->nkeys);
		if (parent_key_text == NULL)
			continue;

		entries[nentries].key_text = parent_key_text;
		entries[nentries].relationship = relationship;
		nentries++;
	}

	if (nentries > 1)
		qsort(entries, nentries, sizeof(GraphQLRelationshipMatchEntry),
			  compare_relationship_match_entries);

	for (i = 0; i < nchildren; i++)
	{
		GraphQLExecObject *child = children[i];
		GraphQLExecRelationshipValue *relationship;

		if (child->join_key_text == NULL)
			continue;

		relationship = find_relationship_match(entries, nentries,
											   child->join_key_text);
		if (relationship != NULL)
		{
			int			newcount = relationship->nitems + 1;

			relationship->items = (GraphQLExecObject **)
				(relationship->items == NULL
				 ? MemoryContextAlloc(mcxt, sizeof(GraphQLExecObject *) * newcount)
				 : repalloc(relationship->items, sizeof(GraphQLExecObject *) * newcount));
			relationship->items[relationship->nitems] = child;
			relationship->nitems = newcount;
		}
	}

	return true;
}

static List *
build_query_order_clause(ParseState *pstate,
						 Oid relid,
						 GraphQLValue *order_by_value,
						 List **targetlist,
						 char **error_message)
{
	List	   *sortlist = NIL;
	List	   *items = NIL;
	ListCell   *lc;
	ParseNamespaceItem *nsitem = linitial_node(ParseNamespaceItem, pstate->p_namespace);
	GraphQLTypeInfo *typeInfo = find_type_by_relid_local(GetGraphQLSchemaSnapshot(GetUserId()),
													 relid);

	if (order_by_value == NULL)
		return NIL;
	if (typeInfo == NULL)
	{
		if (error_message != NULL)
			*error_message = pstrdup("GraphQL execution error: relation metadata is missing for order_by");
		return NIL;
	}

	items = (order_by_value->kind == GRAPHQL_VALUE_LIST)
		? order_by_value->items
		: list_make1(order_by_value);

	foreach(lc, items)
	{
		GraphQLValue *item = lfirst(lc);
		ListCell   *field_lc;

		if (item == NULL || item->kind != GRAPHQL_VALUE_OBJECT)
		{
			if (error_message != NULL)
				*error_message = pstrdup("GraphQL execution error: order_by must be an object or list of objects");
			return NIL;
		}

		foreach(field_lc, item->items)
		{
			GraphQLObjectField *field = lfirst(field_lc);
			GraphQLColumnInfo *column = find_column_by_name_local(typeInfo, field->name);
			SortBy	   *sortby;
			Var		   *var;
			TargetEntry *tle;
			const char *direction_name;

			if (column == NULL)
			{
				if (error_message != NULL)
					*error_message = psprintf("GraphQL execution error: order_by field \"%s\" does not exist", field->name);
				return NIL;
			}
			if (field->value == NULL ||
				(field->value->kind != GRAPHQL_VALUE_ENUM &&
				 field->value->kind != GRAPHQL_VALUE_STRING))
			{
				if (error_message != NULL)
					*error_message = psprintf("GraphQL execution error: order_by field \"%s\" must use a direction enum", field->name);
				return NIL;
			}

			direction_name = field->value->string_value;
			sortby = makeNode(SortBy);
			var = makeVar(nsitem->p_rtindex,
						  column->attnum,
						  column->type_id,
						  -1,
						  get_typcollation(column->type_id),
						  0);
			markVarForSelectPriv(pstate, var);
			tle = makeTargetEntry((Expr *) var,
								  (AttrNumber) (list_length(*targetlist) + 1),
								  pstrdup(field->name),
								  true);
			*targetlist = lappend(*targetlist, tle);
			sortby->node = (Node *) tle;
			sortby->useOp = NIL;
			sortby->location = -1;

			if (strcmp(direction_name, "DESC") == 0)
			{
				sortby->sortby_dir = SORTBY_DESC;
				sortby->sortby_nulls = SORTBY_NULLS_DEFAULT;
			}
			else if (strcmp(direction_name, "ASC_NULLS_LAST") == 0)
			{
				sortby->sortby_dir = SORTBY_ASC;
				sortby->sortby_nulls = SORTBY_NULLS_LAST;
			}
			else if (strcmp(direction_name, "DESC_NULLS_FIRST") == 0)
			{
				sortby->sortby_dir = SORTBY_DESC;
				sortby->sortby_nulls = SORTBY_NULLS_FIRST;
			}
			else
			{
				sortby->sortby_dir = SORTBY_ASC;
				sortby->sortby_nulls = SORTBY_NULLS_DEFAULT;
			}

			sortlist = addTargetToSortList(pstate, tle, sortlist, *targetlist, sortby);
		}
	}

	return sortlist;
}

static Node *
build_query_limit_clause(ParseState *pstate,
						 GraphQLValue *value,
						 GraphQLParamBuildState *param_state,
						 ParseExprKind expr_kind,
						 const char *construct_name,
						 char **error_message)
{
	Node	   *raw = NULL;

	if (value == NULL)
		return NULL;

	if (value->kind == GRAPHQL_VALUE_VARIABLE)
		raw = (Node *) graphql_make_param(param_state, INT8OID, (Datum) 0, true);
	else
		raw = build_graphql_raw_value_node(value, CurrentMemoryContext, error_message);

	if (raw == NULL)
		return NULL;

	return transformLimitClause(pstate, raw, expr_kind, construct_name,
								LIMIT_OPTION_COUNT);
}

static void
build_projection(const GraphQLPlanNode *node,
				 bool include_join_key,
				 const AttrNumber *join_key_attnums,
				 int njoin_key_attnums,
				 GraphQLProjection *projection,
				 MemoryContext mcxt)
{
	ListCell   *lc;
	GraphQLTypeInfo *typeInfo = NULL;

	if (node->kind == GRAPHQL_PLAN_AGGREGATE)
		typeInfo = find_type_by_relid_local(GetGraphQLSchemaSnapshot(GetUserId()),
											node->relid);

	foreach(lc, node->children)
	{
		GraphQLPlanNode *child = lfirst(lc);

		if (child->kind == GRAPHQL_PLAN_COLUMN)
			add_projection_column(projection, node->relid, child->attnum,
								  child->response_name, true, mcxt);
	}

	if (projection->ncolumns == 0 &&
		node->kind == GRAPHQL_PLAN_AGGREGATE &&
		typeInfo != NULL &&
		typeInfo->columns != NIL)
	{
		GraphQLColumnInfo *column = linitial_node(GraphQLColumnInfo, typeInfo->columns);

		add_projection_column(projection, node->relid, column->attnum,
							  NULL, false, mcxt);
	}

	foreach(lc, node->children)
	{
		GraphQLPlanNode *child = lfirst(lc);
		int			i;

		if (child->kind != GRAPHQL_PLAN_RELATIONSHIP)
			continue;

		for (i = 0; i < child->nkeys; i++)
			add_projection_column(projection, node->relid, child->source_keys[i],
								  NULL, false, mcxt);
	}

	if (include_join_key)
	{
		int			i;

		for (i = 0; i < njoin_key_attnums; i++)
			add_projection_column(projection, node->relid, join_key_attnums[i],
								  NULL, false, mcxt);
	}
}

static Node *
build_row_filter_quals_param(ParseState *pstate,
							 const GraphQLPlanNode *node,
							 ParseNamespaceItem *nsitem,
							 GraphQLParamBuildState *param_state,
							 char **error_message)
{
	List	   *clauses = NIL;
	ListCell   *lc;
	Node	   *quals = NULL;

	if (node->row_filter == NULL || *node->row_filter == '\0')
		return NULL;

	if (!split_row_filter_clauses(node->row_filter, &clauses, CurrentMemoryContext))
	{
		if (error_message != NULL)
			*error_message = psprintf("GraphQL execution error: unsupported row filter syntax on relation \"%s\"",
									  get_rel_name(node->relid));
		return NULL;
	}

	foreach(lc, clauses)
	{
		char	   *clause = lfirst(lc);
		char	   *eq = strchr(clause, '=');
		char	   *lhs;
		char	   *rhs;
		AttrNumber	attnum;
		Oid			type_id;
		char	   *rhs_value;
		Oid			typinput;
		Oid			typioparam;
		Datum		value;
		Expr	   *expr;

		if (eq == NULL)
		{
			if (error_message != NULL)
				*error_message = psprintf("GraphQL execution error: unsupported row filter clause \"%s\"",
										  clause);
			return NULL;
		}

		*eq = '\0';
		lhs = trim_in_place(clause);
		rhs = trim_in_place(eq + 1);
		attnum = get_attnum(node->relid, lhs);
		if (attnum == InvalidAttrNumber)
		{
			if (error_message != NULL)
				*error_message = psprintf("GraphQL execution error: row filter column \"%s\" does not exist on relation \"%s\"",
										  lhs, get_rel_name(node->relid));
			return NULL;
		}

		rhs_value = resolve_row_filter_rhs(rhs, error_message);
		if (rhs_value == NULL)
			return NULL;

		type_id = get_atttype(node->relid, attnum);
		getTypeInputInfo(type_id, &typinput, &typioparam);
		value = OidInputFunctionCall(typinput, rhs_value, typioparam, -1);
		expr = build_attnum_param_clause(pstate, nsitem, node->relid, attnum,
										 compatible_oper_opid(list_make1(makeString("=")),
															 type_id, type_id, false),
										 value, false, param_state, error_message);
		if (expr == NULL)
			return NULL;
		quals = make_and_qual(quals, (Node *) expr);
	}
	return quals;
}

static Node *
build_row_filter_quals(ParseState *pstate,
					   const GraphQLPlanNode *node,
					   ParseNamespaceItem *nsitem,
					   char **error_message)
{
	List	   *clauses = NIL;
	ListCell   *lc;
	Node	   *quals = NULL;

	if (node->row_filter == NULL || *node->row_filter == '\0')
		return NULL;

	if (!split_row_filter_clauses(node->row_filter, &clauses, CurrentMemoryContext))
	{
		if (error_message != NULL)
			*error_message = psprintf("GraphQL execution error: unsupported row filter syntax on relation \"%s\"",
									  get_rel_name(node->relid));
		return NULL;
	}

	foreach(lc, clauses)
	{
		char	   *clause = lfirst(lc);
		char	   *eq = strchr(clause, '=');
		char	   *lhs;
		char	   *rhs;
		AttrNumber	attnum;
		Oid			type_id;
		char	   *rhs_value;
		Oid			typinput;
		Oid			typioparam;
		Datum		value;
		Expr	   *expr;

		if (eq == NULL)
		{
			if (error_message != NULL)
				*error_message = psprintf("GraphQL execution error: unsupported row filter clause \"%s\"",
										  clause);
			return NULL;
		}

		*eq = '\0';
		lhs = trim_in_place(clause);
		rhs = trim_in_place(eq + 1);
		attnum = get_attnum(node->relid, lhs);
		if (attnum == InvalidAttrNumber)
		{
			if (error_message != NULL)
				*error_message = psprintf("GraphQL execution error: row filter column \"%s\" does not exist on relation \"%s\"",
										  lhs, get_rel_name(node->relid));
			return NULL;
		}

		rhs_value = resolve_row_filter_rhs(rhs, error_message);
		if (rhs_value == NULL)
			return NULL;

		type_id = get_atttype(node->relid, attnum);
		getTypeInputInfo(type_id, &typinput, &typioparam);
		value = OidInputFunctionCall(typinput, rhs_value, typioparam, -1);
		expr = build_attnum_equality_clause(pstate, nsitem, node->relid, attnum,
											value, false, error_message);
		if (expr == NULL)
			return NULL;
		quals = make_and_qual(quals, (Node *) expr);
	}
	return quals;
}

static Node *
build_join_parent_quals(ParseState *pstate,
						const GraphQLPlanNode *node,
						ParseNamespaceItem *nsitem,
						GraphQLExecObject **join_parents,
						int njoin_parents,
						GraphQLParamBuildState *param_state,
						char **error_message)
{
	List	   *or_clauses = NIL;
	List	   *seen_keys = NIL;
	int			i;

	for (i = 0; i < njoin_parents; i++)
	{
		GraphQLExecObject *parent = join_parents[i];
		char	   *key_text;
		Node	   *and_quals = NULL;
		int			k;
		bool		duplicate = false;
		ListCell   *lc;

		key_text = build_object_join_key(parent, node->source_keys, node->nkeys);
		if (key_text == NULL)
			continue;

		foreach(lc, seen_keys)
		{
			if (strcmp((char *) lfirst(lc), key_text) == 0)
			{
				duplicate = true;
				break;
			}
		}
		if (duplicate)
			continue;
		seen_keys = lappend(seen_keys, key_text);

		for (k = 0; k < node->nkeys; k++)
		{
			GraphQLExecFieldValue *field = find_exec_field(parent, node->source_keys[k]);
			Expr	   *expr;

			if (field == NULL || field->isnull)
			{
				and_quals = NULL;
				break;
			}

			expr = build_attnum_equality_clause(pstate, nsitem, node->relid,
												node->target_keys[k],
												field->value,
												field->isnull,
												error_message);
			if (param_state != NULL)
				expr = build_attnum_param_clause(pstate, nsitem, node->relid,
												 node->target_keys[k],
												 compatible_oper_opid(list_make1(makeString("=")),
																	 get_atttype(node->relid, node->target_keys[k]),
																	 get_atttype(node->relid, node->target_keys[k]),
																	 false),
												 field->value,
												 field->isnull,
												 param_state,
												 error_message);
			if (expr == NULL)
				return NULL;
			and_quals = make_and_qual(and_quals, (Node *) expr);
		}

		if (and_quals != NULL)
			or_clauses = lappend(or_clauses, and_quals);
	}

	if (or_clauses == NIL)
		return (Node *) makeBoolConst(false, false);
	if (list_length(or_clauses) == 1)
		return linitial(or_clauses);
	return (Node *) make_orclause(or_clauses);
}

static Expr *
build_attnum_equality_clause(ParseState *pstate,
							 ParseNamespaceItem *nsitem,
							 Oid relid,
							 AttrNumber attnum,
							 Datum value,
							 bool isnull,
							 char **error_message)
{
	Oid			type_id;
	TypeCacheEntry *typentry;
	Oid			collation;
	bool		typbyval;
	int16		typlen;
	Var		   *var;
	Const	   *cst;

	if (isnull)
		return NULL;

	type_id = get_atttype(relid, attnum);
	typentry = lookup_type_cache(type_id, TYPECACHE_EQ_OPR);
	if (!OidIsValid(typentry->eq_opr))
	{
		if (error_message != NULL)
			*error_message = psprintf("GraphQL execution error: type \"%s\" has no equality operator",
									  format_type_be(type_id));
		return NULL;
	}

	collation = get_typcollation(type_id);
	typbyval = get_typbyval(type_id);
	typlen = get_typlen(type_id);

	var = makeVar(nsitem->p_rtindex,
				  attnum,
				  type_id,
				  -1,
				  collation,
				  0);
	markVarForSelectPriv(pstate, var);

	cst = makeConst(type_id,
					-1,
					collation,
					typlen,
					datumCopy(value, typbyval, typlen),
					false,
					typbyval);

	return make_opclause(typentry->eq_opr,
						 BOOLOID,
						 false,
						 (Expr *) var,
						 (Expr *) cst,
						 InvalidOid,
						 collation);
}

static Expr *
build_attnum_param_clause(ParseState *pstate,
						  ParseNamespaceItem *nsitem,
						  Oid relid,
						  AttrNumber attnum,
						  Oid operator_oid,
						  Datum value,
						  bool isnull,
						  GraphQLParamBuildState *param_state,
						  char **error_message)
{
	Oid			type_id;
	Oid			collation;
	Var		   *var;
	Param	   *param;

	if (isnull)
		return NULL;
	if (!OidIsValid(operator_oid))
	{
		if (error_message != NULL)
			*error_message = psprintf("GraphQL execution error: invalid operator for relation \"%s\" attribute %d",
									  get_rel_name(relid), attnum);
		return NULL;
	}

	type_id = get_atttype(relid, attnum);
	collation = get_typcollation(type_id);
	var = makeVar(nsitem->p_rtindex,
				  attnum,
				  type_id,
				  -1,
				  collation,
				  0);
	markVarForSelectPriv(pstate, var);
	param = graphql_make_param(param_state, type_id, value, false);

	return make_opclause(operator_oid,
						 BOOLOID,
						 false,
						 (Expr *) var,
						 (Expr *) param,
						 InvalidOid,
						 collation);
}

static Jsonb *
execute_mutation_node(const GraphQLPlanNode *node,
					  const GraphQLSchema *schema,
					  MemoryContext mcxt,
					  char **error_message)
{
	switch (node->kind)
	{
		case GRAPHQL_PLAN_MUTATION_INSERT:
			return execute_insert_mutation(node, schema, mcxt, error_message);
		case GRAPHQL_PLAN_MUTATION_UPDATE:
			return execute_update_mutation(node, schema, mcxt, error_message);
		case GRAPHQL_PLAN_MUTATION_DELETE:
			return execute_delete_mutation(node, schema, mcxt, error_message);
		default:
			break;
	}

	if (error_message != NULL)
		*error_message = pstrdup("GraphQL execution error: unsupported mutation node");
	return NULL;
}

static Jsonb *
execute_insert_mutation(const GraphQLPlanNode *node,
						const GraphQLSchema *schema,
						MemoryContext mcxt,
						char **error_message)
{
	GraphQLTypeInfo *typeInfo = find_type_by_relid_local(schema, node->relid);
	InsertStmt *stmt;
	SelectStmt *values_stmt;
	List	   *objects;
	ListCell   *lc;
	List	   *insert_columns = NIL;
	GraphQLExecObject **returned_objects = NULL;
	int			nreturned_objects = 0;
	uint64		affected_rows = 0;

	if (typeInfo == NULL)
	{
		if (error_message != NULL)
			*error_message = pstrdup("GraphQL execution error: mutation relation type is unavailable");
		return NULL;
	}

	objects = normalize_graphql_objects(node->mutation_objects, mcxt, error_message);
	if (objects == NIL)
		return NULL;

	stmt = makeNode(InsertStmt);
	stmt->relation = make_relation_rangevar(node->relid, mcxt);
	values_stmt = makeNode(SelectStmt);
	values_stmt->valuesLists = NIL;

	foreach(lc, typeInfo->columns)
	{
		GraphQLColumnInfo *column = lfirst(lc);
		ResTarget  *target;

		if (!column->insertable)
			continue;

		target = makeNode(ResTarget);
		target->name = MemoryContextStrdup(mcxt, column->column_name);
		stmt->cols = lappend(stmt->cols, target);
		insert_columns = lappend(insert_columns, column);
	}

	foreach(lc, objects)
	{
		GraphQLValue *row_value = lfirst(lc);
		List	   *exprs = NIL;
		ListCell   *cc;

		foreach(cc, insert_columns)
		{
			GraphQLColumnInfo *column = lfirst(cc);
			GraphQLObjectField *field = find_graphql_object_field(row_value, column->graphql_name);
			Node	   *expr;

			if (field == NULL)
				field = find_graphql_object_field(row_value, column->column_name);

			if (field == NULL)
			{
				SetToDefault *defexpr = makeNode(SetToDefault);

				defexpr->typeId = column->type_id;
				defexpr->typeMod = column->type_mod;
				defexpr->collation = get_typcollation(column->type_id);
				defexpr->location = -1;
				expr = (Node *) defexpr;
			}
			else
			{
				expr = build_graphql_raw_value_node(field->value, mcxt, error_message);
				if (expr == NULL)
					return NULL;
			}

			exprs = lappend(exprs, expr);
		}

		values_stmt->valuesLists = lappend(values_stmt->valuesLists, exprs);
	}

	stmt->selectStmt = (Node *) values_stmt;
	stmt->returningClause = build_mutation_returning_clause(node, mcxt);
	if (execute_raw_dml_mutation((Node *) stmt, node, schema,
								 &returned_objects, &nreturned_objects,
								 &affected_rows,
								 mcxt, error_message) == NULL)
		return NULL;
	if (affected_rows > 0)
		CommandCounterIncrement();
	if (!execute_nested_insert_writes(node, schema, typeInfo, objects,
									  returned_objects, nreturned_objects, mcxt,
									  error_message))
		return NULL;
	if (!execute_nested_update_delete_writes(schema, typeInfo, objects,
											 returned_objects, nreturned_objects, mcxt,
											 error_message))
		return NULL;
	if (affected_rows > 0)
		CommandCounterIncrement();
	if (node->children != NIL)
	{
		GraphQLExecObject **refetched_objects;
		int			nrefetched_objects = 0;

		refetched_objects = refetch_inserted_rows(node, typeInfo,
												  returned_objects, nreturned_objects,
												  &nrefetched_objects,
												  mcxt, error_message);
		if (refetched_objects == NULL && nrefetched_objects == 0 &&
			error_message != NULL && *error_message != NULL)
			return NULL;
		if (nrefetched_objects > 0)
		{
			returned_objects = refetched_objects;
			nreturned_objects = nrefetched_objects;
		}
		else if (!refresh_relationship_payloads(node, returned_objects, nreturned_objects,
												mcxt, error_message))
			return NULL;
	}
	return build_mutation_result_json(node, affected_rows,
									  returned_objects, nreturned_objects,
									  mcxt);
}

static Jsonb *
execute_update_mutation(const GraphQLPlanNode *node,
						const GraphQLSchema *schema,
						MemoryContext mcxt,
						char **error_message)
{
	UpdateStmt *stmt;
	GraphQLTypeInfo *typeInfo = find_type_by_relid_local(schema, node->relid);
	GraphQLValue *set_value = node->mutation_set;
	ListCell   *lc;
	GraphQLExecObject **returned_objects = NULL;
	GraphQLExecObject **prefetched_objects = NULL;
	int			nreturned_objects = 0;
	int			nprefetched_objects = 0;
	List	   *nested_inputs = NIL;
	int			i;
	uint64		affected_rows = 0;

	if (set_value == NULL || set_value->kind != GRAPHQL_VALUE_OBJECT)
	{
		if (error_message != NULL)
			*error_message = pstrdup("GraphQL execution error: update set argument must be an object");
		return NULL;
	}

	stmt = makeNode(UpdateStmt);
	stmt->relation = make_relation_rangevar(node->relid, mcxt);
	stmt->whereClause = build_where_clause_from_graphql_value(node->mutation_where,
															  mcxt, error_message);
	if (stmt->whereClause == NULL)
		return NULL;

	foreach(lc, set_value->items)
	{
		GraphQLObjectField *field = lfirst(lc);
		GraphQLColumnInfo *column;
		GraphQLRelationshipInfo *relationship;
		ResTarget  *target = makeNode(ResTarget);

		column = find_column_by_name_local(typeInfo, field->name);
		if (column == NULL)
		{
			relationship = find_relationship_by_name_local(typeInfo, field->name);
			if (relationship != NULL)
				continue;

			if (error_message != NULL)
				*error_message = psprintf("GraphQL execution error: update field \"%s\" does not map to a column on \"%s\"",
										  field->name,
										  typeInfo ? typeInfo->graphql_name : "<unknown>");
			return NULL;
		}

		target->name = MemoryContextStrdup(mcxt, column->column_name);
		target->val = build_graphql_raw_value_node(field->value, mcxt, error_message);
		if (target->val == NULL)
			return NULL;
		stmt->targetList = lappend(stmt->targetList, target);
	}

	stmt->returningClause = build_mutation_returning_clause(node, mcxt);
	if (stmt->targetList == NIL)
	{
		prefetched_objects = fetch_mutation_target_rows(node, typeInfo,
														false,
														&nprefetched_objects,
														mcxt, error_message);
		returned_objects = prefetched_objects;
		nreturned_objects = nprefetched_objects;
		ereport(LOG,
				(errmsg("graphql nested-only update prefetch relid=%u matched=%d",
						node->relid,
						nreturned_objects)));
		if (returned_objects == NULL && nreturned_objects == 0 &&
			error_message != NULL && *error_message != NULL)
			return NULL;
		affected_rows = (uint64) nreturned_objects;
	}
	else if (execute_raw_dml_mutation((Node *) stmt, node, schema,
									  &returned_objects, &nreturned_objects,
									  &affected_rows,
									  mcxt, error_message) == NULL)
		return NULL;
	if (affected_rows > 0)
		CommandCounterIncrement();

	for (i = 0; i < nreturned_objects; i++)
		nested_inputs = lappend(nested_inputs, clone_graphql_value(set_value, mcxt));
	if (!execute_nested_insert_writes(node, schema, typeInfo, nested_inputs,
									  returned_objects, nreturned_objects, mcxt,
									  error_message))
		return NULL;
	if (!execute_nested_update_delete_writes(schema, typeInfo, nested_inputs,
											 returned_objects, nreturned_objects, mcxt,
											 error_message))
		return NULL;
	if (affected_rows > 0 || nested_inputs != NIL)
		CommandCounterIncrement();
	if (node->children != NIL)
	{
		GraphQLExecObject **refetched_objects;
		int			nrefetched_objects = 0;

		refetched_objects = fetch_mutation_target_rows(node, typeInfo,
													   true,
													   &nrefetched_objects,
													   mcxt, error_message);
		ereport(LOG,
				(errmsg("graphql update returning refetch relid=%u rows=%d",
						node->relid,
						nrefetched_objects)));
		if (refetched_objects == NULL && nrefetched_objects == 0 &&
			error_message != NULL && *error_message != NULL)
			return NULL;
		if (nrefetched_objects > 0 || affected_rows == 0 || prefetched_objects == NULL)
		{
			returned_objects = refetched_objects;
			nreturned_objects = nrefetched_objects;
		}
		else
		{
			returned_objects = prefetched_objects;
			nreturned_objects = nprefetched_objects;
		}
	}
	if (!refresh_relationship_payloads(node, returned_objects, nreturned_objects,
									   mcxt, error_message))
		return NULL;
	return build_mutation_result_json(node, affected_rows,
									  returned_objects, nreturned_objects,
									  mcxt);
}

static Jsonb *
execute_delete_mutation(const GraphQLPlanNode *node,
						const GraphQLSchema *schema,
						MemoryContext mcxt,
						char **error_message)
{
	DeleteStmt *stmt;
	GraphQLExecObject **returned_objects = NULL;
	int			nreturned_objects = 0;
	uint64		affected_rows = 0;

	stmt = makeNode(DeleteStmt);
	stmt->relation = make_relation_rangevar(node->relid, mcxt);
	stmt->whereClause = build_where_clause_from_graphql_value(node->mutation_where,
															  mcxt, error_message);
	if (stmt->whereClause == NULL)
		return NULL;
	stmt->returningClause = build_mutation_returning_clause(node, mcxt);
	if (execute_raw_dml_mutation((Node *) stmt, node, schema,
								 &returned_objects, &nreturned_objects,
								 &affected_rows,
								 mcxt, error_message) == NULL)
		return NULL;
	if (affected_rows > 0)
		CommandCounterIncrement();
	if (!refresh_relationship_payloads(node, returned_objects, nreturned_objects,
									   mcxt, error_message))
		return NULL;
	return build_mutation_result_json(node, affected_rows,
									  returned_objects, nreturned_objects,
									  mcxt);
}

static Jsonb *
execute_raw_dml_mutation(Node *stmt_node,
						 const GraphQLPlanNode *node,
						 const GraphQLSchema *schema,
						 GraphQLExecObject ***out_objects,
						 int *out_nobjects,
						 uint64 *out_affected_rows,
						 MemoryContext mcxt,
						 char **error_message)
{
	RawStmt    *raw_stmt;
	Query	   *query;
	List	   *rewritten;
	PlannedStmt *planned;
	GraphQLProjection projection;
	QueryDesc   *query_desc;
	DestReceiver *dest;
	Tuplestorestate *tstore = NULL;
	TupleTableSlot *slot = NULL;
	GraphQLExecObject **objects = NULL;
	int			nobjects = 0;
	int			capacity = 0;
	uint64		affected_rows = 0;
	ListCell   *lc;

	raw_stmt = makeNode(RawStmt);
	raw_stmt->stmt = stmt_node;
	raw_stmt->stmt_location = 0;
	raw_stmt->stmt_len = 0;

	ereport(LOG,
			(errmsg("graphql mutation: begin execute kind=%d relid=%u returning=%s",
					(int) node->kind,
					node->relid,
					(node->children != NIL) ? "true" : "false")));

	query = parse_analyze_fixedparams(raw_stmt, "graphql", NULL, 0, NULL);
	ereport(LOG, (errmsg("graphql mutation: parse complete")));
	rewritten = pg_rewrite_query(query);
	if (list_length(rewritten) != 1)
	{
		if (error_message != NULL)
			*error_message = pstrdup("GraphQL execution error: rewrite produced an unsupported mutation shape");
		return NULL;
	}

	planned = pg_plan_query(linitial_node(Query, rewritten),
							"graphql",
							0,
							NULL,
							NULL);
	ereport(LOG, (errmsg("graphql mutation: plan complete")));

	projection.columns = NULL;
	projection.ncolumns = 0;
	projection.capacity = 0;
	build_projection(node, false, NULL, 0, &projection, mcxt);

	if (projection.ncolumns > 0)
	{
		dest = CreateDestReceiver(DestTuplestore);
		tstore = tuplestore_begin_heap(false, false, work_mem);
		SetTuplestoreDestReceiverParams(dest, tstore, mcxt, true, NULL, NULL);
	}
	else
		dest = None_Receiver;

	query_desc = CreateQueryDesc(planned,
								 "graphql",
								 GetActiveSnapshot(),
								 InvalidSnapshot,
								 dest,
								 NULL,
								 NULL,
								 0);
	ExecutorStart(query_desc, 0);
	ereport(LOG, (errmsg("graphql mutation: executor start complete")));
	ExecutorRun(query_desc, ForwardScanDirection, 0);
	ereport(LOG, (errmsg("graphql mutation: executor run complete")));
	affected_rows = query_desc->estate->es_processed;
	ExecutorFinish(query_desc);
	ereport(LOG, (errmsg("graphql mutation: executor finish complete affected_rows=%llu",
						 (unsigned long long) affected_rows)));

	if (projection.ncolumns > 0)
	{
		slot = MakeSingleTupleTableSlot(query_desc->tupDesc, &TTSOpsMinimalTuple);
		ereport(LOG, (errmsg("graphql mutation: draining returning tuplestore")));
		while (tuplestore_gettupleslot(tstore, true, false, slot))
		{
			GraphQLExecObject *object;
			int			rel_count = 0;
			int			field_idx;
			int			rel_idx;

			foreach(lc, node->children)
			{
				GraphQLPlanNode *child = lfirst(lc);

				if (child->kind == GRAPHQL_PLAN_RELATIONSHIP)
					rel_count++;
			}

			object = MemoryContextAllocZero(mcxt, sizeof(GraphQLExecObject));
			object->relid = node->relid;
			object->nfields = projection.ncolumns;
			object->fields = MemoryContextAllocZero(mcxt,
													sizeof(GraphQLExecFieldValue) * projection.ncolumns);
			object->nrelationships = rel_count;
			object->relationships = (rel_count > 0)
				? MemoryContextAllocZero(mcxt, sizeof(GraphQLExecRelationshipValue) * rel_count)
				: NULL;

			for (field_idx = 0; field_idx < projection.ncolumns; field_idx++)
			{
				GraphQLProjectionColumn *column = &projection.columns[field_idx];
				bool		isnull;
				Datum		value;

				value = slot_getattr(slot, field_idx + 1, &isnull);
				object->fields[field_idx].attnum = column->attnum;
				object->fields[field_idx].response_name = column->response_name;
				object->fields[field_idx].type_id = column->type_id;
				object->fields[field_idx].isnull = isnull;
				object->fields[field_idx].emit = column->emit;
				object->fields[field_idx].value = isnull ? (Datum) 0 :
					datumCopy(value, get_typbyval(column->type_id), get_typlen(column->type_id));
			}

			rel_idx = 0;
			foreach(lc, node->children)
			{
				GraphQLPlanNode *child = lfirst(lc);

				if (child->kind != GRAPHQL_PLAN_RELATIONSHIP)
					continue;
				object->relationships[rel_idx].field_name =
					child->response_name;
				object->relationships[rel_idx].is_array = child->is_array;
				rel_idx++;
			}

			if (nobjects >= capacity)
			{
				capacity = (capacity == 0) ? 8 : capacity * 2;
				objects = (GraphQLExecObject **)
					(objects == NULL
					 ? MemoryContextAlloc(mcxt, sizeof(GraphQLExecObject *) * capacity)
					 : repalloc(objects, sizeof(GraphQLExecObject *) * capacity));
			}
			objects[nobjects++] = object;
			ExecClearTuple(slot);
		}
		ereport(LOG,
				(errmsg("graphql mutation: drained returning tuplestore nobjects=%d",
						nobjects)));
	}

	if (slot != NULL)
		ExecDropSingleTupleTableSlot(slot);
	if (dest != None_Receiver)
		dest->rDestroy(dest);
	if (tstore != NULL)
		tuplestore_end(tstore);

	ExecutorEnd(query_desc);
	FreeQueryDesc(query_desc);

	foreach(lc, node->children)
	{
		GraphQLPlanNode *child = lfirst(lc);

		if (child->kind == GRAPHQL_PLAN_RELATIONSHIP &&
			!hydrate_relationships(objects, nobjects, child, mcxt, error_message))
			return NULL;
	}
	release_exec_object_transients_array(objects, nobjects);
	ereport(LOG, (errmsg("graphql mutation: relationship hydration complete")));

	if (out_objects != NULL)
		*out_objects = objects;
	if (out_nobjects != NULL)
		*out_nobjects = nobjects;
	if (out_affected_rows != NULL)
		*out_affected_rows = affected_rows;

	return build_mutation_result_json(node, affected_rows, objects, nobjects, mcxt);
}

static RangeVar *
make_relation_rangevar(Oid relid, MemoryContext mcxt)
{
	RangeVar   *rv = makeNode(RangeVar);

	rv->schemaname = MemoryContextStrdup(mcxt, get_namespace_name(get_rel_namespace(relid)));
	rv->relname = MemoryContextStrdup(mcxt, get_rel_name(relid));
	rv->inh = true;
	rv->relpersistence = RELPERSISTENCE_PERMANENT;
	rv->location = -1;
	return rv;
}

static ReturningClause *
build_mutation_returning_clause(const GraphQLPlanNode *node,
								MemoryContext mcxt)
{
	GraphQLProjection projection;
	ReturningClause *ret;
	int			i;

	if (node->children == NIL)
		return NULL;

	projection.columns = NULL;
	projection.ncolumns = 0;
	projection.capacity = 0;
	build_projection(node, false, NULL, 0, &projection, mcxt);
	if (projection.ncolumns == 0)
		return NULL;

	ret = makeNode(ReturningClause);
	for (i = 0; i < projection.ncolumns; i++)
	{
		ResTarget  *target = makeNode(ResTarget);
		ColumnRef  *colref = makeNode(ColumnRef);

		colref->fields = list_make1(makeString(MemoryContextStrdup(mcxt,
																  get_attname(node->relid,
																			  projection.columns[i].attnum,
																			  false))));
		colref->location = -1;
		target->name = NULL;
		target->indirection = NIL;
		target->val = (Node *) colref;
		target->location = -1;
		ret->exprs = lappend(ret->exprs, target);
	}

	return ret;
}

static Node *
build_graphql_raw_value_node(GraphQLValue *value,
							 MemoryContext mcxt,
							 char **error_message)
{
	A_Const    *aconst;

	if (value == NULL)
		return NULL;

	switch (value->kind)
	{
		case GRAPHQL_VALUE_NULL:
			aconst = makeNode(A_Const);
			aconst->isnull = true;
			aconst->location = -1;
			return (Node *) aconst;
		case GRAPHQL_VALUE_INT:
			aconst = makeNode(A_Const);
			aconst->val.ival.type = T_Integer;
			aconst->val.ival.ival = (int) value->int_value;
			aconst->location = -1;
			return (Node *) aconst;
		case GRAPHQL_VALUE_FLOAT:
			aconst = makeNode(A_Const);
			aconst->val.fval.type = T_Float;
			aconst->val.fval.fval = psprintf("%g", value->float_value);
			aconst->location = -1;
			return (Node *) aconst;
		case GRAPHQL_VALUE_STRING:
		case GRAPHQL_VALUE_ENUM:
			return makeStringConst(MemoryContextStrdup(mcxt, value->string_value), -1);
		case GRAPHQL_VALUE_BOOL:
			aconst = makeNode(A_Const);
			aconst->val.boolval.type = T_Boolean;
			aconst->val.boolval.boolval = value->bool_value;
			aconst->location = -1;
			return (Node *) aconst;
		case GRAPHQL_VALUE_LIST:
		{
			A_ArrayExpr *arrayexpr = makeNode(A_ArrayExpr);
			ListCell   *lc;

			foreach(lc, value->items)
			{
				Node	   *elem = build_graphql_raw_value_node(lfirst(lc), mcxt, error_message);

				if (elem == NULL)
					return NULL;
				arrayexpr->elements = lappend(arrayexpr->elements, elem);
			}
			arrayexpr->location = -1;
			return (Node *) arrayexpr;
		}
		default:
			break;
	}

	if (error_message != NULL)
		*error_message = pstrdup("GraphQL execution error: unsupported mutation value");
	return NULL;
}

static Node *
build_where_clause_from_graphql_value(GraphQLValue *value,
									  MemoryContext mcxt,
									  char **error_message)
{
	return build_where_object_clause(value, mcxt, error_message);
}

static Node *
build_where_object_clause(GraphQLValue *value,
						  MemoryContext mcxt,
						  char **error_message)
{
	ListCell   *lc;
	Node	   *quals = NULL;

	if (value == NULL || value->kind != GRAPHQL_VALUE_OBJECT)
	{
		if (error_message != NULL)
			*error_message = pstrdup("GraphQL execution error: where argument must be an object");
		return NULL;
	}

	foreach(lc, value->items)
	{
		GraphQLObjectField *field = lfirst(lc);
		Node	   *clause;

		if (strcmp(field->name, "_and") == 0 ||
			strcmp(field->name, "_or") == 0 ||
			strcmp(field->name, "_not") == 0)
			clause = build_where_logical_clause(field->name, field->value,
												mcxt, error_message);
		else
			clause = build_where_comparison_node(field->name, field->value,
												 mcxt, error_message);

		if (clause == NULL)
			return NULL;
		quals = make_and_qual(quals, clause);
	}

	return quals;
}

static Node *
build_where_logical_clause(const char *operator_name,
						   GraphQLValue *value,
						   MemoryContext mcxt,
						   char **error_message)
{
	List	   *clauses = NIL;
	ListCell   *lc;

	if (strcmp(operator_name, "_not") == 0)
	{
		Node	   *clause = build_where_object_clause(value, mcxt, error_message);

		if (clause == NULL)
			return NULL;
		return (Node *) makeBoolExpr(NOT_EXPR, list_make1(clause), -1);
	}

	if (value == NULL || value->kind != GRAPHQL_VALUE_LIST)
	{
		if (error_message != NULL)
			*error_message = psprintf("GraphQL execution error: %s expects a list of objects",
									  operator_name);
		return NULL;
	}

	foreach(lc, value->items)
	{
		GraphQLValue *item = lfirst(lc);
		Node	   *clause = build_where_object_clause(item, mcxt, error_message);

		if (clause == NULL)
			return NULL;
		clauses = lappend(clauses, clause);
	}

	if (clauses == NIL)
	{
		if (error_message != NULL)
			*error_message = psprintf("GraphQL execution error: %s cannot be empty",
									  operator_name);
		return NULL;
	}

	if (strcmp(operator_name, "_and") == 0)
		return (Node *) makeBoolExpr(AND_EXPR, clauses, -1);
	return (Node *) makeBoolExpr(OR_EXPR, clauses, -1);
}

static Node *
build_where_comparison_node(const char *field_name,
							GraphQLValue *value,
							MemoryContext mcxt,
							char **error_message)
{
	ListCell   *lc;
	Node	   *quals = NULL;

	if (value != NULL && value->kind == GRAPHQL_VALUE_OBJECT)
	{
		foreach(lc, value->items)
		{
			GraphQLObjectField *op = lfirst(lc);
			Node	   *clause = build_where_operator_node(field_name,
														op->name,
														op->value,
														mcxt,
														error_message);

			if (clause == NULL)
				return NULL;
			quals = make_and_qual(quals, clause);
		}
		return quals;
	}

	return build_where_operator_node(field_name, "_eq", value, mcxt, error_message);
}

static Node *
build_where_operator_node(const char *field_name,
						  const char *operator_name,
						  GraphQLValue *value,
						  MemoryContext mcxt,
						  char **error_message)
{
	ColumnRef  *colref;
	Node	   *rhs;
	List	   *or_clauses = NIL;
	ListCell   *lc;

	colref = build_where_column_ref(field_name, mcxt);

	if (strcmp(operator_name, "_is_null") == 0)
	{
		bool		is_null;
		NullTest   *nulltest;

		if (value == NULL || value->kind != GRAPHQL_VALUE_BOOL)
		{
			if (error_message != NULL)
				*error_message = psprintf("GraphQL execution error: _is_null for \"%s\" expects a boolean",
										  field_name);
			return NULL;
		}

		is_null = value->bool_value;
		nulltest = makeNode(NullTest);
		nulltest->arg = (Expr *) colref;
		nulltest->nulltesttype = is_null ? IS_NULL : IS_NOT_NULL;
		nulltest->argisrow = false;
		nulltest->location = -1;
		return (Node *) nulltest;
	}

	if (strcmp(operator_name, "_in") == 0)
	{
		if (value == NULL || value->kind != GRAPHQL_VALUE_LIST)
		{
			if (error_message != NULL)
				*error_message = psprintf("GraphQL execution error: _in for \"%s\" expects a list",
										  field_name);
			return NULL;
		}

		foreach(lc, value->items)
		{
			Node	   *eq_clause = build_where_operator_node(field_name, "_eq",
															lfirst(lc), mcxt,
															error_message);

			if (eq_clause == NULL)
				return NULL;
			or_clauses = lappend(or_clauses, eq_clause);
		}

		if (or_clauses == NIL)
			return (Node *) makeBoolConst(false, false);
		if (list_length(or_clauses) == 1)
			return linitial(or_clauses);
		return (Node *) makeBoolExpr(OR_EXPR, or_clauses, -1);
	}

	rhs = build_graphql_raw_value_node(value, mcxt, error_message);
	if (rhs == NULL)
		return NULL;

	if (strcmp(operator_name, "_eq") == 0)
		return (Node *) makeSimpleA_Expr(AEXPR_OP, "=",
										 (Node *) colref,
										 rhs,
										 -1);
	if (strcmp(operator_name, "_neq") == 0)
		return (Node *) makeSimpleA_Expr(AEXPR_OP, "<>",
										 (Node *) colref,
										 rhs,
										 -1);
	if (strcmp(operator_name, "_gt") == 0)
		return (Node *) makeSimpleA_Expr(AEXPR_OP, ">",
										 (Node *) colref,
										 rhs,
										 -1);
	if (strcmp(operator_name, "_gte") == 0)
		return (Node *) makeSimpleA_Expr(AEXPR_OP, ">=",
										 (Node *) colref,
										 rhs,
										 -1);
	if (strcmp(operator_name, "_lt") == 0)
		return (Node *) makeSimpleA_Expr(AEXPR_OP, "<",
										 (Node *) colref,
										 rhs,
										 -1);
	if (strcmp(operator_name, "_lte") == 0)
		return (Node *) makeSimpleA_Expr(AEXPR_OP, "<=",
										 (Node *) colref,
										 rhs,
										 -1);

	if (error_message != NULL)
		*error_message = psprintf("GraphQL execution error: unsupported where operator \"%s\" on field \"%s\"",
								  operator_name, field_name);
	return NULL;
}

static ColumnRef *
build_where_column_ref(const char *field_name, MemoryContext mcxt)
{
	ColumnRef  *colref = makeNode(ColumnRef);

	colref->fields = list_make1(makeString(MemoryContextStrdup(mcxt, field_name)));
	colref->location = -1;
	return colref;
}

static GraphQLObjectField *
find_graphql_object_field(GraphQLValue *value, const char *field_name)
{
	ListCell   *lc;

	if (value == NULL || value->kind != GRAPHQL_VALUE_OBJECT)
		return NULL;

	foreach(lc, value->items)
	{
		GraphQLObjectField *field = lfirst(lc);

		if (strcmp(field->name, field_name) == 0)
			return field;
	}

	return NULL;
}

static List *
normalize_graphql_objects(GraphQLValue *value,
						  MemoryContext mcxt,
						  char **error_message)
{
	if (value == NULL)
		return NIL;
	if (value->kind == GRAPHQL_VALUE_LIST)
		return value->items;
	if (value->kind == GRAPHQL_VALUE_OBJECT)
		return list_make1(value);

	if (error_message != NULL)
		*error_message = pstrdup("GraphQL execution error: objects argument must be an object or list of objects");
	return NIL;
}

static GraphQLValue *
graphql_value_from_jsonb_container(JsonbContainer *container,
								   MemoryContext mcxt)
{
	JsonbValue	jbv;

	jbv.type = jbvBinary;
	jbv.val.binary.data = container;
	jbv.val.binary.len = 0;
	return graphql_value_from_jsonb_value(&jbv, mcxt);
}

static GraphQLValue *
graphql_value_from_jsonb_value(JsonbValue *jbv,
							   MemoryContext mcxt)
{
	GraphQLValue *value = MemoryContextAllocZero(mcxt, sizeof(GraphQLValue));

	switch (jbv->type)
	{
		case jbvNull:
			value->kind = GRAPHQL_VALUE_NULL;
			return value;
		case jbvBool:
			value->kind = GRAPHQL_VALUE_BOOL;
			value->bool_value = jbv->val.boolean;
			return value;
		case jbvString:
			value->kind = GRAPHQL_VALUE_STRING;
			value->string_value = pnstrdup(jbv->val.string.val, jbv->val.string.len);
			return value;
		case jbvNumeric:
		{
			char *numeric_text = DatumGetCString(DirectFunctionCall1(numeric_out,
																	NumericGetDatum(jbv->val.numeric)));

			if (strchr(numeric_text, '.') != NULL || strchr(numeric_text, 'e') != NULL ||
				strchr(numeric_text, 'E') != NULL)
			{
				value->kind = GRAPHQL_VALUE_FLOAT;
				value->float_value = strtod(numeric_text, NULL);
			}
			else
			{
				value->kind = GRAPHQL_VALUE_INT;
				value->int_value = strtoll(numeric_text, NULL, 10);
			}
			return value;
		}
		case jbvBinary:
		{
			JsonbIterator *it = JsonbIteratorInit(jbv->val.binary.data);
			JsonbIteratorToken token;
			JsonbValue	elem;

			token = JsonbIteratorNext(&it, &elem, false);
			if (token == WJB_BEGIN_OBJECT)
			{
				value->kind = GRAPHQL_VALUE_OBJECT;
				while ((token = JsonbIteratorNext(&it, &elem, false)) != WJB_END_OBJECT)
				{
					GraphQLObjectField *field;
					JsonbValue	val;

					if (token != WJB_KEY)
						continue;
					(void) JsonbIteratorNext(&it, &val, false);
					field = MemoryContextAllocZero(mcxt, sizeof(GraphQLObjectField));
					field->name = pnstrdup(elem.val.string.val, elem.val.string.len);
					field->value = graphql_value_from_jsonb_value(&val, mcxt);
					value->items = lappend(value->items, field);
				}
				return value;
			}
			if (token == WJB_BEGIN_ARRAY)
			{
				value->kind = GRAPHQL_VALUE_LIST;
				while ((token = JsonbIteratorNext(&it, &elem, false)) != WJB_END_ARRAY)
				{
					if (token == WJB_ELEM)
						value->items = lappend(value->items,
											   graphql_value_from_jsonb_value(&elem, mcxt));
				}
				return value;
			}
			break;
		}
		default:
			break;
	}

	return value;
}

static char *
graphql_value_text(GraphQLValue *value)
{
	if (value == NULL || value->kind == GRAPHQL_VALUE_NULL)
		return NULL;

	switch (value->kind)
	{
		case GRAPHQL_VALUE_INT:
			return psprintf(INT64_FORMAT, value->int_value);
		case GRAPHQL_VALUE_FLOAT:
			return psprintf("%.17g", value->float_value);
		case GRAPHQL_VALUE_STRING:
		case GRAPHQL_VALUE_ENUM:
		case GRAPHQL_VALUE_VARIABLE:
			return value->string_value;
		case GRAPHQL_VALUE_BOOL:
			return pstrdup(value->bool_value ? "true" : "false");
		default:
			break;
	}

	return NULL;
}

static bool
resolve_operation_variables(const GraphQLDocument *document,
							const char *operation_name,
							GraphQLCompiledQuery *query,
							GraphQLValue *variables,
							MemoryContext mcxt,
							char **error_message)
{
	GraphQLOperation *operation = NULL;
	ListCell   *lc;
	GraphQLValue *resolved_variables;

	foreach(lc, document->operations)
	{
		GraphQLOperation *candidate = lfirst(lc);

		if ((operation_name == NULL || *operation_name == '\0') &&
			query->operation_name == candidate->name)
		{
			operation = candidate;
			break;
		}
		if (query->operation_name != NULL && candidate->name != NULL &&
			strcmp(query->operation_name, candidate->name) == 0)
		{
			operation = candidate;
			break;
		}
	}
	if (operation == NULL)
		operation = linitial(document->operations);

	resolved_variables = (variables != NULL) ? variables :
		MemoryContextAllocZero(mcxt, sizeof(GraphQLValue));
	if (resolved_variables->kind == 0)
		resolved_variables->kind = GRAPHQL_VALUE_OBJECT;

	foreach(lc, operation->variable_definitions)
	{
		GraphQLVariableDefinition *definition = lfirst(lc);
		GraphQLValue *runtime_value = find_graphql_variable_value(resolved_variables,
																  definition->name);

		if (runtime_value == NULL && definition->default_value != NULL)
		{
			GraphQLObjectField *field = MemoryContextAllocZero(mcxt, sizeof(GraphQLObjectField));

			field->name = MemoryContextStrdup(mcxt, definition->name);
			field->value = clone_graphql_value(definition->default_value, mcxt);
			resolved_variables->items = lappend(resolved_variables->items, field);
			runtime_value = field->value;
		}

		if (runtime_value == NULL && definition->type != NULL && definition->type->non_null)
		{
			if (error_message != NULL)
				*error_message = psprintf("GraphQL execution error: variable \"$%s\" is required",
										  definition->name);
			return false;
		}
		if (runtime_value != NULL &&
			!coerce_graphql_variable_value(&runtime_value, definition->type, mcxt,
										   error_message))
			return false;
	}

	foreach(lc, query->roots)
	{
		if (!resolve_plan_node_variables(lfirst(lc), resolved_variables, mcxt, error_message))
			return false;
	}

	return true;
}

static bool
coerce_graphql_variable_value(GraphQLValue **value_ptr,
							  GraphQLTypeRef *type,
							  MemoryContext mcxt,
							  char **error_message)
{
	GraphQLValue *value = *value_ptr;

	if (type == NULL || value == NULL)
		return true;

	if (value->kind == GRAPHQL_VALUE_NULL)
	{
		if (type->non_null)
		{
			if (error_message != NULL)
				*error_message = psprintf("GraphQL execution error: non-null variable of type \"%s\" received null",
										  type->name);
			return false;
		}
		return true;
	}

	if (type->is_list)
	{
		List	   *coerced_items = NIL;
		ListCell   *lc;

		if (value->kind != GRAPHQL_VALUE_LIST)
		{
			GraphQLValue *wrapper = MemoryContextAllocZero(mcxt, sizeof(GraphQLValue));

			wrapper->kind = GRAPHQL_VALUE_LIST;
			wrapper->items = list_make1(value);
			*value_ptr = value = wrapper;
		}

		foreach(lc, value->items)
		{
			GraphQLValue *item = lfirst(lc);
			GraphQLTypeRef elem_type = {0};

			elem_type.name = type->name;
			elem_type.non_null = type->element_non_null;
			if (!coerce_graphql_variable_value(&item, &elem_type, mcxt, error_message))
				return false;
			coerced_items = lappend(coerced_items, item);
		}
		value->items = coerced_items;
		return true;
	}

	if (strcmp(type->name, "Int") == 0)
	{
		if (value->kind == GRAPHQL_VALUE_INT)
			return true;
		if (value->kind == GRAPHQL_VALUE_FLOAT)
		{
			if (value->float_value != (double) ((int64) value->float_value))
			{
				if (error_message != NULL)
					*error_message = pstrdup("GraphQL execution error: Int variable cannot contain a fractional value");
				return false;
			}
			value->kind = GRAPHQL_VALUE_INT;
			value->int_value = (int64) value->float_value;
			return true;
		}
		if (value->kind == GRAPHQL_VALUE_STRING)
		{
			char *endptr = NULL;

			value->int_value = strtoll(value->string_value, &endptr, 10);
			if (endptr == NULL || *endptr != '\0')
			{
				if (error_message != NULL)
					*error_message = pstrdup("GraphQL execution error: Int variable must be numeric");
				return false;
			}
			value->kind = GRAPHQL_VALUE_INT;
			return true;
		}
	}
	else if (strcmp(type->name, "Float") == 0)
	{
		if (value->kind == GRAPHQL_VALUE_FLOAT)
			return true;
		if (value->kind == GRAPHQL_VALUE_INT)
		{
			value->kind = GRAPHQL_VALUE_FLOAT;
			value->float_value = (double) value->int_value;
			return true;
		}
		if (value->kind == GRAPHQL_VALUE_STRING)
		{
			char *endptr = NULL;

			value->float_value = strtod(value->string_value, &endptr);
			if (endptr == NULL || *endptr != '\0')
			{
				if (error_message != NULL)
					*error_message = pstrdup("GraphQL execution error: Float variable must be numeric");
				return false;
			}
			value->kind = GRAPHQL_VALUE_FLOAT;
			return true;
		}
	}
	else if (strcmp(type->name, "String") == 0 || strcmp(type->name, "ID") == 0)
	{
		if (value->kind == GRAPHQL_VALUE_STRING)
			return true;
		if (value->kind == GRAPHQL_VALUE_INT)
		{
			value->kind = GRAPHQL_VALUE_STRING;
			value->string_value = psprintf(INT64_FORMAT, value->int_value);
			return true;
		}
		if (value->kind == GRAPHQL_VALUE_BOOL)
		{
			value->kind = GRAPHQL_VALUE_STRING;
			value->string_value = pstrdup(value->bool_value ? "true" : "false");
			return true;
		}
	}
	else if (strcmp(type->name, "Boolean") == 0)
	{
		if (value->kind == GRAPHQL_VALUE_BOOL)
			return true;
		if (value->kind == GRAPHQL_VALUE_STRING)
		{
			if (pg_strcasecmp(value->string_value, "true") == 0)
			{
				value->kind = GRAPHQL_VALUE_BOOL;
				value->bool_value = true;
				return true;
			}
			if (pg_strcasecmp(value->string_value, "false") == 0)
			{
				value->kind = GRAPHQL_VALUE_BOOL;
				value->bool_value = false;
				return true;
			}
		}
	}
	else
		return true;

	if (error_message != NULL)
		*error_message = psprintf("GraphQL execution error: variable value does not match declared type \"%s\"",
								  type->name);
	return false;
}

static GraphQLValue *
find_graphql_variable_value(GraphQLValue *variables, const char *name)
{
	GraphQLObjectField *field = find_graphql_object_field(variables, name);

	return (field != NULL) ? field->value : NULL;
}

static GraphQLValue *
clone_graphql_value(GraphQLValue *value, MemoryContext mcxt)
{
	GraphQLValue *copy;
	ListCell   *lc;

	if (value == NULL)
		return NULL;

	copy = MemoryContextAllocZero(mcxt, sizeof(GraphQLValue));
	memcpy(copy, value, sizeof(GraphQLValue));
	if (value->string_value != NULL)
		copy->string_value = MemoryContextStrdup(mcxt, value->string_value);
	copy->items = NIL;

	foreach(lc, value->items)
	{
		if (value->kind == GRAPHQL_VALUE_OBJECT)
		{
			GraphQLObjectField *field = lfirst(lc);
			GraphQLObjectField *field_copy = MemoryContextAllocZero(mcxt, sizeof(GraphQLObjectField));

			field_copy->name = MemoryContextStrdup(mcxt, field->name);
			field_copy->value = clone_graphql_value(field->value, mcxt);
			copy->items = lappend(copy->items, field_copy);
		}
		else
			copy->items = lappend(copy->items, clone_graphql_value(lfirst(lc), mcxt));
	}

	return copy;
}

static bool
resolve_graphql_value_variables(GraphQLValue **value_ptr,
								GraphQLValue *variables,
								MemoryContext mcxt,
								char **error_message)
{
	GraphQLValue *value = *value_ptr;
	ListCell   *lc;

	if (value == NULL)
		return true;

	if (value->kind == GRAPHQL_VALUE_VARIABLE)
	{
		GraphQLValue *resolved = find_graphql_variable_value(variables, value->string_value);

		if (resolved == NULL)
		{
			if (error_message != NULL)
				*error_message = psprintf("GraphQL execution error: variable \"$%s\" was not provided",
										  value->string_value);
			return false;
		}
		*value_ptr = clone_graphql_value(resolved, mcxt);
		return true;
	}

	if (value->kind == GRAPHQL_VALUE_OBJECT)
	{
		foreach(lc, value->items)
		{
			GraphQLObjectField *field = lfirst(lc);

			if (!resolve_graphql_value_variables(&field->value, variables, mcxt, error_message))
				return false;
		}
	}
	else if (value->kind == GRAPHQL_VALUE_LIST)
	{
		foreach(lc, value->items)
		{
			GraphQLValue *item = lfirst(lc);

			if (!resolve_graphql_value_variables(&item, variables, mcxt, error_message))
				return false;
			lfirst(lc) = item;
		}
	}

	return true;
}

static bool
resolve_plan_node_variables(GraphQLPlanNode *node,
							GraphQLValue *variables,
							MemoryContext mcxt,
							char **error_message)
{
	ListCell   *lc;

	foreach(lc, node->arguments)
	{
		GraphQLArgument *argument = lfirst(lc);

		if (!resolve_graphql_value_variables(&argument->value, variables, mcxt, error_message))
			return false;
	}
	if (!resolve_graphql_value_variables(&node->mutation_objects, variables, mcxt, error_message) ||
		!resolve_graphql_value_variables(&node->mutation_where, variables, mcxt, error_message) ||
		!resolve_graphql_value_variables(&node->mutation_set, variables, mcxt, error_message) ||
		!resolve_graphql_value_variables(&node->query_order_by, variables, mcxt, error_message) ||
		!resolve_graphql_value_variables(&node->query_limit, variables, mcxt, error_message) ||
		!resolve_graphql_value_variables(&node->query_offset, variables, mcxt, error_message))
		return false;

	foreach(lc, node->children)
	{
		if (!resolve_plan_node_variables(lfirst(lc), variables, mcxt, error_message))
			return false;
	}

	return true;
}

static GraphQLRelationshipInfo *
find_relationship_by_name_local(const GraphQLTypeInfo *typeInfo,
								const char *field_name)
{
	ListCell   *lc;

	foreach(lc, typeInfo->relationships)
	{
		GraphQLRelationshipInfo *relationship = lfirst(lc);

		if (strcmp(relationship->field_name, field_name) == 0)
			return relationship;
	}
	return NULL;
}

static GraphQLColumnInfo *
find_column_by_name_local(const GraphQLTypeInfo *typeInfo,
						  const char *field_name)
{
	ListCell   *lc;

	if (typeInfo == NULL || field_name == NULL)
		return NULL;

	foreach(lc, typeInfo->columns)
	{
		GraphQLColumnInfo *column = lfirst(lc);

		if (strcmp(column->graphql_name, field_name) == 0 ||
			strcmp(column->column_name, field_name) == 0)
			return column;
	}

	return NULL;
}

static bool
graphql_value_has_nested_operation_keys(GraphQLValue *value)
{
	if (value == NULL || value->kind != GRAPHQL_VALUE_OBJECT)
		return false;

	return find_graphql_object_field(value, "insert") != NULL ||
		find_graphql_object_field(value, "update") != NULL ||
		find_graphql_object_field(value, "delete") != NULL ||
		(find_graphql_object_field(value, "data") != NULL &&
		 list_length(value->items) == 1);
}

static GraphQLValue *
extract_nested_insert_value(GraphQLValue *value)
{
	GraphQLObjectField *field;

	if (value == NULL)
		return NULL;
	if (value->kind == GRAPHQL_VALUE_LIST)
		return value;
	if (value->kind != GRAPHQL_VALUE_OBJECT)
		return value;

	field = find_graphql_object_field(value, "insert");
	if (field != NULL)
		return field->value;
	field = find_graphql_object_field(value, "data");
	if (field != NULL &&
		list_length(value->items) == 1 &&
		find_graphql_object_field(value, "update") == NULL &&
		find_graphql_object_field(value, "delete") == NULL)
		return field->value;
	if (graphql_value_has_nested_operation_keys(value))
		return NULL;
	return value;
}

static GraphQLValue *
extract_nested_update_value(GraphQLValue *value)
{
	GraphQLObjectField *field;

	if (value == NULL || value->kind != GRAPHQL_VALUE_OBJECT)
		return NULL;

	field = find_graphql_object_field(value, "update");
	if (field != NULL)
		return field->value;
	return NULL;
}

static GraphQLValue *
extract_nested_delete_value(GraphQLValue *value)
{
	GraphQLObjectField *field;

	if (value == NULL || value->kind != GRAPHQL_VALUE_OBJECT)
		return NULL;

	field = find_graphql_object_field(value, "delete");
	return (field != NULL) ? field->value : NULL;
}

static bool
execute_nested_insert_writes(const GraphQLPlanNode *node,
							 const GraphQLSchema *schema,
							 const GraphQLTypeInfo *typeInfo,
							 List *input_objects,
							 GraphQLExecObject **objects,
							 int nobjects,
							 MemoryContext mcxt,
							 char **error_message)
{
	ListCell   *lc;
	int			idx = 0;

	if (typeInfo == NULL || input_objects == NIL || objects == NULL || nobjects <= 0)
		return true;

	foreach(lc, input_objects)
	{
		GraphQLValue *input_object = lfirst(lc);
		ListCell   *fc;
		GraphQLExecObject *parent_object;

		if (idx >= nobjects)
			break;
		parent_object = objects[idx++];
		if (input_object == NULL || input_object->kind != GRAPHQL_VALUE_OBJECT)
			continue;

		foreach(fc, input_object->items)
		{
			GraphQLObjectField *field = lfirst(fc);
			GraphQLRelationshipInfo *relationship;
			GraphQLTypeInfo *target_type;
			GraphQLPlanNode child_node;
			GraphQLValue *child_objects;

			relationship = find_relationship_by_name_local(typeInfo, field->name);
			if (relationship == NULL || !relationship->is_inbound)
				continue;

			target_type = find_type_by_relid_local(schema, relationship->target_relid);
			if (target_type == NULL)
				continue;

			child_objects = build_nested_child_objects(relationship,
													   extract_nested_insert_value(field->value),
													   parent_object, mcxt,
													   error_message);
			if (child_objects == NULL)
			{
				if (error_message == NULL || *error_message == NULL)
					continue;
				return false;
			}

			memset(&child_node, 0, sizeof(child_node));
			child_node.kind = GRAPHQL_PLAN_MUTATION_INSERT;
			child_node.field_name = relationship->field_name;
			child_node.response_name = relationship->field_name;
			child_node.relid = relationship->target_relid;
			child_node.mutation_objects = child_objects;
			child_node.children = build_internal_returning_columns(target_type, mcxt);
			child_node.mutation_return_affected_rows = false;

			if (GraphQLPolicyHasRowFilter(target_type->relid, schema->role_id))
				child_node.row_filter = pstrdup(GraphQLPolicyGetRowFilter(target_type->relid,
																		 schema->role_id));

			if (execute_insert_mutation(&child_node, schema, mcxt, error_message) == NULL &&
				error_message != NULL && *error_message != NULL)
				return false;
		}
	}

	return true;
}

static bool
execute_nested_update_delete_writes(const GraphQLSchema *schema,
									const GraphQLTypeInfo *typeInfo,
									List *input_objects,
									GraphQLExecObject **objects,
									int nobjects,
									MemoryContext mcxt,
									char **error_message)
{
	ListCell   *lc;
	int			idx = 0;

	if (typeInfo == NULL || input_objects == NIL || objects == NULL || nobjects <= 0)
		return true;

	foreach(lc, input_objects)
	{
		GraphQLValue *input_object = lfirst(lc);
		ListCell   *fc;
		GraphQLExecObject *parent_object;

		if (idx >= nobjects)
			break;
		parent_object = objects[idx++];
		if (input_object == NULL || input_object->kind != GRAPHQL_VALUE_OBJECT)
			continue;

		foreach(fc, input_object->items)
		{
			GraphQLObjectField *field = lfirst(fc);
			GraphQLRelationshipInfo *relationship;
			GraphQLTypeInfo *target_type;
			GraphQLValue *parent_where;
			GraphQLValue *update_value;
			GraphQLValue *delete_value;
			List	   *ops;
			ListCell   *oc;

			relationship = find_relationship_by_name_local(typeInfo, field->name);
			if (relationship == NULL || !relationship->is_inbound)
				continue;
			if (!graphql_value_has_nested_operation_keys(field->value))
				continue;

			target_type = find_type_by_relid_local(schema, relationship->target_relid);
			if (target_type == NULL)
				continue;

			parent_where = build_relationship_parent_where(relationship, parent_object,
														   mcxt, error_message);
			if (parent_where == NULL)
				return false;

			update_value = extract_nested_update_value(field->value);
			if (update_value != NULL)
			{
				ops = (update_value->kind == GRAPHQL_VALUE_LIST)
					? update_value->items
					: list_make1(update_value);

				foreach(oc, ops)
				{
					GraphQLValue *spec = lfirst(oc);
					GraphQLObjectField *where_field;
					GraphQLObjectField *set_field;
					GraphQLValue *where_value = NULL;
					GraphQLValue *set_payload = NULL;
					GraphQLPlanNode child_node;

					if (spec == NULL || spec->kind != GRAPHQL_VALUE_OBJECT)
					{
						if (error_message != NULL)
							*error_message = psprintf("GraphQL execution error: nested update for \"%s\" must be an object or list of objects",
													  relationship->field_name);
						return false;
					}

					where_field = find_graphql_object_field(spec, "where");
					set_field = find_graphql_object_field(spec, "set");
					if (set_field != NULL)
						set_payload = clone_graphql_value(set_field->value, mcxt);
					else
						set_payload = clone_graphql_value(spec, mcxt);
					if (set_payload == NULL || set_payload->kind != GRAPHQL_VALUE_OBJECT)
					{
						if (error_message != NULL)
							*error_message = psprintf("GraphQL execution error: nested update for \"%s\" requires an object set payload",
													  relationship->field_name);
						return false;
					}

					where_value = (where_field != NULL)
						? clone_graphql_value(where_field->value, mcxt)
						: NULL;

					memset(&child_node, 0, sizeof(child_node));
					child_node.kind = GRAPHQL_PLAN_MUTATION_UPDATE;
					child_node.field_name = relationship->field_name;
					child_node.response_name = relationship->field_name;
					child_node.relid = relationship->target_relid;
					child_node.mutation_set = set_payload;
					child_node.mutation_where = merge_where_values(parent_where,
															   where_value,
															   mcxt);
					child_node.children = build_internal_returning_columns(target_type, mcxt);
					child_node.mutation_return_affected_rows = false;

					if (GraphQLPolicyHasRowFilter(target_type->relid, schema->role_id))
						child_node.row_filter = pstrdup(GraphQLPolicyGetRowFilter(target_type->relid,
																				 schema->role_id));

					if (execute_update_mutation(&child_node, schema, mcxt, error_message) == NULL)
						return false;
				}
			}

			delete_value = extract_nested_delete_value(field->value);
			if (delete_value != NULL)
			{
				ops = (delete_value->kind == GRAPHQL_VALUE_LIST)
					? delete_value->items
					: list_make1(delete_value);

				foreach(oc, ops)
				{
					GraphQLValue *spec = lfirst(oc);
					GraphQLObjectField *where_field;
					GraphQLValue *where_value = NULL;
					GraphQLPlanNode child_node;

					if (spec != NULL && spec->kind == GRAPHQL_VALUE_BOOL)
					{
						if (!spec->bool_value)
							continue;
					}
					else if (spec != NULL && spec->kind == GRAPHQL_VALUE_OBJECT)
					{
						where_field = find_graphql_object_field(spec, "where");
						where_value = (where_field != NULL)
							? clone_graphql_value(where_field->value, mcxt)
							: clone_graphql_value(spec, mcxt);
					}
					else if (spec != NULL && spec->kind != GRAPHQL_VALUE_NULL)
					{
						if (error_message != NULL)
							*error_message = psprintf("GraphQL execution error: nested delete for \"%s\" must be true, an object, or a list of those",
													  relationship->field_name);
						return false;
					}

					memset(&child_node, 0, sizeof(child_node));
					child_node.kind = GRAPHQL_PLAN_MUTATION_DELETE;
					child_node.field_name = relationship->field_name;
					child_node.response_name = relationship->field_name;
					child_node.relid = relationship->target_relid;
					child_node.mutation_where = merge_where_values(parent_where,
															   where_value,
															   mcxt);
					child_node.children = NIL;
					child_node.mutation_return_affected_rows = false;

					if (GraphQLPolicyHasRowFilter(target_type->relid, schema->role_id))
						child_node.row_filter = pstrdup(GraphQLPolicyGetRowFilter(target_type->relid,
																				 schema->role_id));

					if (!execute_delete_with_inbound_dependents(schema, target_type,
																child_node.mutation_where,
																mcxt, error_message))
						return false;
				}
			}
		}
	}

	return true;
}

static bool
delete_inbound_dependents_for_objects(const GraphQLSchema *schema,
									  const GraphQLTypeInfo *typeInfo,
									  GraphQLExecObject **objects,
									  int nobjects,
									  MemoryContext mcxt,
									  char **error_message)
{
	ListCell   *lc;
	int			i;

	if (typeInfo == NULL || objects == NULL || nobjects <= 0)
		return true;

	foreach(lc, typeInfo->relationships)
	{
		GraphQLRelationshipInfo *relationship = lfirst(lc);
		GraphQLTypeInfo *target_type;

		if (!relationship->is_inbound)
			continue;

		target_type = find_type_by_relid_local(schema, relationship->target_relid);
		if (target_type == NULL)
			continue;

		for (i = 0; i < nobjects; i++)
		{
			GraphQLValue *where_value;

			where_value = build_relationship_parent_where(relationship,
														  objects[i],
														  mcxt,
														  error_message);
			if (where_value == NULL)
				return false;
			if (!execute_delete_with_inbound_dependents(schema, target_type,
														where_value,
														mcxt, error_message))
				return false;
		}
	}

	return true;
}

static bool
execute_delete_with_inbound_dependents(const GraphQLSchema *schema,
									   const GraphQLTypeInfo *typeInfo,
									   GraphQLValue *where_value,
									   MemoryContext mcxt,
									   char **error_message)
{
	GraphQLPlanNode fetch_node;
	GraphQLPlanNode delete_node;
	GraphQLExecObject **matched_objects = NULL;
	int			nmatched_objects = 0;

	if (typeInfo == NULL || where_value == NULL)
		return true;

	memset(&fetch_node, 0, sizeof(fetch_node));
	fetch_node.kind = GRAPHQL_PLAN_ROOT;
	fetch_node.field_name = typeInfo->graphql_name;
	fetch_node.response_name = typeInfo->graphql_name;
	fetch_node.relid = typeInfo->relid;
	fetch_node.mutation_where = where_value;
	fetch_node.children = build_internal_returning_columns(typeInfo, mcxt);
	if (GraphQLPolicyHasRowFilter(typeInfo->relid, schema->role_id))
		fetch_node.row_filter = pstrdup(GraphQLPolicyGetRowFilter(typeInfo->relid,
																 schema->role_id));

	matched_objects = fetch_mutation_target_rows(&fetch_node, typeInfo, false,
												 &nmatched_objects, mcxt,
												 error_message);
	if (matched_objects == NULL && nmatched_objects == 0 &&
		error_message != NULL && *error_message != NULL)
		return false;
	if (nmatched_objects == 0)
		return true;
	if (!delete_inbound_dependents_for_objects(schema, typeInfo, matched_objects,
											   nmatched_objects, mcxt,
											   error_message))
		return false;

	memset(&delete_node, 0, sizeof(delete_node));
	delete_node.kind = GRAPHQL_PLAN_MUTATION_DELETE;
	delete_node.field_name = typeInfo->graphql_name;
	delete_node.response_name = typeInfo->graphql_name;
	delete_node.relid = typeInfo->relid;
	delete_node.mutation_where = where_value;
	delete_node.children = NIL;
	delete_node.mutation_return_affected_rows = false;
	if (GraphQLPolicyHasRowFilter(typeInfo->relid, schema->role_id))
		delete_node.row_filter = pstrdup(GraphQLPolicyGetRowFilter(typeInfo->relid,
																  schema->role_id));

	return execute_delete_mutation(&delete_node, schema, mcxt, error_message) != NULL;
}

static List *
build_internal_returning_columns(const GraphQLTypeInfo *typeInfo,
								 MemoryContext mcxt)
{
	List	   *children = NIL;
	ListCell   *lc;

	if (typeInfo == NULL)
		return NIL;

	foreach(lc, typeInfo->columns)
	{
		GraphQLColumnInfo *column = lfirst(lc);
		GraphQLPlanNode *child = MemoryContextAllocZero(mcxt, sizeof(GraphQLPlanNode));

		child->kind = GRAPHQL_PLAN_COLUMN;
		child->field_name = MemoryContextStrdup(mcxt, column->graphql_name);
		child->response_name = MemoryContextStrdup(mcxt, column->graphql_name);
		child->relid = typeInfo->relid;
		child->attnum = column->attnum;
		children = lappend(children, child);
	}

	return children;
}

static GraphQLValue *
build_nested_child_objects(const GraphQLRelationshipInfo *relationship,
						   GraphQLValue *nested_value,
						   GraphQLExecObject *parent_object,
						   MemoryContext mcxt,
						   char **error_message)
{
	GraphQLValue *child_objects;
	ListCell   *lc;

	if (nested_value == NULL)
		return NULL;

	child_objects = clone_graphql_value(nested_value, mcxt);
	if (child_objects->kind == GRAPHQL_VALUE_OBJECT)
	{
		if (!inject_relationship_fk_fields(child_objects, relationship, parent_object,
										   mcxt, error_message))
			return NULL;
		return child_objects;
	}
	if (child_objects->kind != GRAPHQL_VALUE_LIST)
	{
		if (error_message != NULL)
			*error_message = psprintf("GraphQL execution error: nested write for \"%s\" must be an object or list",
									  relationship->field_name);
		return NULL;
	}

	foreach(lc, child_objects->items)
	{
		GraphQLValue *child = lfirst(lc);

		if (!inject_relationship_fk_fields(child, relationship, parent_object,
										   mcxt, error_message))
			return NULL;
	}

	return child_objects;
}

static bool
inject_relationship_fk_fields(GraphQLValue *child_object,
							  const GraphQLRelationshipInfo *relationship,
							  GraphQLExecObject *parent_object,
							  MemoryContext mcxt,
							  char **error_message)
{
	int			i;

	if (child_object == NULL || child_object->kind != GRAPHQL_VALUE_OBJECT)
	{
		if (error_message != NULL)
			*error_message = psprintf("GraphQL execution error: nested child for \"%s\" must be an object",
									  relationship->field_name);
		return false;
	}

	for (i = 0; i < relationship->nkeys; i++)
	{
		GraphQLExecFieldValue *parent_field = find_exec_field(parent_object,
															 relationship->source_keys[i]);
		GraphQLObjectField *field;
		char	   *target_name;

		if (parent_field == NULL || parent_field->isnull)
		{
			if (error_message != NULL)
				*error_message = psprintf("GraphQL execution error: nested write for \"%s\" is missing parent key data",
										  relationship->field_name);
			return false;
		}

		target_name = pstrdup(get_attname(relationship->target_relid,
										 relationship->target_keys[i], false));
		field = find_graphql_object_field(child_object, target_name);
		if (field == NULL)
		{
			field = MemoryContextAllocZero(mcxt, sizeof(GraphQLObjectField));
			field->name = MemoryContextStrdup(mcxt, target_name);
			child_object->items = lappend(child_object->items, field);
		}
		field->value = datum_to_graphql_value(parent_field->value, parent_field->type_id,
											  parent_field->isnull, mcxt, error_message);
		if (field->value == NULL)
			return false;
	}

	return true;
}

static GraphQLValue *
build_relationship_parent_where(const GraphQLRelationshipInfo *relationship,
								GraphQLExecObject *parent_object,
								MemoryContext mcxt,
								char **error_message)
{
	GraphQLValue *where_value;
	int			i;

	if (relationship == NULL || parent_object == NULL)
		return NULL;

	where_value = MemoryContextAllocZero(mcxt, sizeof(GraphQLValue));
	where_value->kind = GRAPHQL_VALUE_OBJECT;

	for (i = 0; i < relationship->nkeys; i++)
	{
		GraphQLExecFieldValue *parent_field = find_exec_field(parent_object,
															 relationship->source_keys[i]);
		GraphQLValue *eq_wrapper;
		GraphQLObjectField *column_field;
		GraphQLObjectField *eq_field;

		if (parent_field == NULL || parent_field->isnull)
		{
			if (error_message != NULL)
				*error_message = psprintf("GraphQL execution error: nested write for \"%s\" is missing parent key data",
										  relationship->field_name);
			return NULL;
		}

		column_field = MemoryContextAllocZero(mcxt, sizeof(GraphQLObjectField));
		column_field->name = pstrdup(get_attname(relationship->target_relid,
												relationship->target_keys[i], false));
		eq_wrapper = MemoryContextAllocZero(mcxt, sizeof(GraphQLValue));
		eq_wrapper->kind = GRAPHQL_VALUE_OBJECT;
		eq_field = MemoryContextAllocZero(mcxt, sizeof(GraphQLObjectField));
		eq_field->name = pstrdup("_eq");
		eq_field->value = datum_to_graphql_value(parent_field->value,
												 parent_field->type_id,
												 parent_field->isnull,
												 mcxt,
												 error_message);
		if (eq_field->value == NULL)
			return NULL;
		eq_wrapper->items = lappend(eq_wrapper->items, eq_field);
		column_field->value = eq_wrapper;
		where_value->items = lappend(where_value->items, column_field);
	}

	return where_value;
}

static GraphQLValue *
merge_where_values(GraphQLValue *left,
				   GraphQLValue *right,
				   MemoryContext mcxt)
{
	GraphQLValue *merged;
	GraphQLValue *list_value;
	GraphQLObjectField *and_field;

	if (left == NULL)
		return clone_graphql_value(right, mcxt);
	if (right == NULL)
		return clone_graphql_value(left, mcxt);

	merged = MemoryContextAllocZero(mcxt, sizeof(GraphQLValue));
	merged->kind = GRAPHQL_VALUE_OBJECT;
	and_field = MemoryContextAllocZero(mcxt, sizeof(GraphQLObjectField));
	and_field->name = pstrdup("_and");
	list_value = MemoryContextAllocZero(mcxt, sizeof(GraphQLValue));
	list_value->kind = GRAPHQL_VALUE_LIST;
	list_value->items = lappend(list_value->items, clone_graphql_value(left, mcxt));
	list_value->items = lappend(list_value->items, clone_graphql_value(right, mcxt));
	and_field->value = list_value;
	merged->items = lappend(merged->items, and_field);

	return merged;
}

static bool
refresh_relationship_payloads(const GraphQLPlanNode *node,
							  GraphQLExecObject **objects,
							  int nobjects,
							  MemoryContext mcxt,
							  char **error_message)
{
	ListCell   *lc;
	int			i;

	if (objects == NULL || nobjects <= 0 || node->children == NIL)
		return true;

	for (i = 0; i < nobjects; i++)
	{
		GraphQLExecObject *object = objects[i];
		int			r;

		for (r = 0; r < object->nrelationships; r++)
		{
			object->relationships[r].items = NULL;
			object->relationships[r].nitems = 0;
		}
	}

	foreach(lc, node->children)
	{
		GraphQLPlanNode *child = lfirst(lc);

		if (child->kind != GRAPHQL_PLAN_RELATIONSHIP)
			continue;
		if (!hydrate_relationships(objects, nobjects, child, mcxt, error_message))
			return false;
	}

	return true;
}

static GraphQLExecObject **
fetch_mutation_target_rows(const GraphQLPlanNode *node,
						  const GraphQLTypeInfo *typeInfo,
						  bool include_response_children,
						  int *nobjects,
						  MemoryContext mcxt,
						  char **error_message)
{
	GraphQLPlanNode fetch_node;

	memset(&fetch_node, 0, sizeof(fetch_node));
	fetch_node.kind = GRAPHQL_PLAN_ROOT;
	fetch_node.field_name = (typeInfo != NULL && typeInfo->graphql_name != NULL)
		? typeInfo->graphql_name
		: node->field_name;
	fetch_node.response_name = fetch_node.field_name;
	fetch_node.relid = node->relid;
	fetch_node.row_filter = node->row_filter;
	fetch_node.mutation_where = node->mutation_where;
	fetch_node.children = (include_response_children && node->children != NIL)
		? node->children
		: build_internal_returning_columns(typeInfo, mcxt);

	return execute_node_rows_planned(&fetch_node, nobjects,
									 false, NULL, 0, NULL, 0,
									 mcxt, error_message);
}

static bool
lookup_relation_identity_attnums(Oid relid,
								 AttrNumber **attnums,
								 int *nattnums,
								 MemoryContext mcxt)
{
	Relation	rel;
	Relation	indexRel;
	int			i;
	int			nkeys;

	*attnums = NULL;
	*nattnums = 0;

	rel = table_open(relid, AccessShareLock);
	if (!OidIsValid(rel->rd_pkindex))
	{
		table_close(rel, AccessShareLock);
		return false;
	}

	indexRel = index_open(rel->rd_pkindex, AccessShareLock);
	nkeys = indexRel->rd_index->indnkeyatts;
	if (nkeys <= 0)
	{
		index_close(indexRel, AccessShareLock);
		table_close(rel, AccessShareLock);
		return false;
	}

	*attnums = MemoryContextAlloc(mcxt, sizeof(AttrNumber) * nkeys);
	for (i = 0; i < nkeys; i++)
		(*attnums)[i] = indexRel->rd_index->indkey.values[i];
	*nattnums = nkeys;

	index_close(indexRel, AccessShareLock);
	table_close(rel, AccessShareLock);
	return true;
}

static GraphQLValue *
build_exec_object_identity_where(Oid relid,
								 const AttrNumber *attnums,
								 int nattnums,
								 GraphQLExecObject *object,
								 MemoryContext mcxt,
								 char **error_message)
{
	GraphQLValue *where_value;
	int			i;

	where_value = MemoryContextAllocZero(mcxt, sizeof(GraphQLValue));
	where_value->kind = GRAPHQL_VALUE_OBJECT;

	for (i = 0; i < nattnums; i++)
	{
		GraphQLExecFieldValue *field = find_exec_field(object, attnums[i]);
		GraphQLValue *eq_wrapper;
		GraphQLObjectField *column_field;
		GraphQLObjectField *eq_field;

		if (field == NULL || field->isnull)
		{
			if (error_message != NULL)
				*error_message = psprintf("GraphQL execution error: inserted row on relation \"%s\" is missing identity column \"%s\"",
										  get_rel_name(relid),
										  get_attname(relid, attnums[i], false));
			return NULL;
		}

		column_field = MemoryContextAllocZero(mcxt, sizeof(GraphQLObjectField));
		column_field->name = MemoryContextStrdup(mcxt,
												 get_attname(relid, attnums[i], false));
		eq_wrapper = MemoryContextAllocZero(mcxt, sizeof(GraphQLValue));
		eq_wrapper->kind = GRAPHQL_VALUE_OBJECT;
		eq_field = MemoryContextAllocZero(mcxt, sizeof(GraphQLObjectField));
		eq_field->name = MemoryContextStrdup(mcxt, "_eq");
		eq_field->value = datum_to_graphql_value(field->value,
												 field->type_id,
												 field->isnull,
												 mcxt,
												 error_message);
		if (eq_field->value == NULL)
			return NULL;
		eq_wrapper->items = lappend(eq_wrapper->items, eq_field);
		column_field->value = eq_wrapper;
		where_value->items = lappend(where_value->items, column_field);
	}

	return where_value;
}

static GraphQLValue *
build_identity_where_value(Oid relid,
						   const AttrNumber *attnums,
						   int nattnums,
						   GraphQLExecObject **objects,
						   int nobjects,
						   MemoryContext mcxt,
						   char **error_message)
{
	GraphQLValue *where_value;
	int			i;

	if (objects == NULL || nobjects <= 0)
		return NULL;

	if (nobjects == 1)
		return build_exec_object_identity_where(relid, attnums, nattnums,
												objects[0], mcxt, error_message);

	where_value = MemoryContextAllocZero(mcxt, sizeof(GraphQLValue));
	where_value->kind = GRAPHQL_VALUE_OBJECT;

	{
		GraphQLObjectField *or_field = MemoryContextAllocZero(mcxt, sizeof(GraphQLObjectField));
		GraphQLValue *or_list = MemoryContextAllocZero(mcxt, sizeof(GraphQLValue));

		or_field->name = MemoryContextStrdup(mcxt, "_or");
		or_list->kind = GRAPHQL_VALUE_LIST;

		for (i = 0; i < nobjects; i++)
		{
			GraphQLValue *object_where = build_exec_object_identity_where(relid,
																		 attnums,
																		 nattnums,
																		 objects[i],
																		 mcxt,
																		 error_message);

			if (object_where == NULL)
				return NULL;
			or_list->items = lappend(or_list->items, object_where);
		}

		or_field->value = or_list;
		where_value->items = lappend(where_value->items, or_field);
	}

	return where_value;
}

static GraphQLExecObject **
refetch_inserted_rows(const GraphQLPlanNode *node,
					  const GraphQLTypeInfo *typeInfo,
					  GraphQLExecObject **seed_objects,
					  int nseed_objects,
					  int *nobjects,
					  MemoryContext mcxt,
					  char **error_message)
{
	GraphQLPlanNode fetch_node;
	AttrNumber *identity_attnums = NULL;
	int			nidentity_attnums = 0;

	*nobjects = 0;

	if (seed_objects == NULL || nseed_objects <= 0 || node->children == NIL)
		return NULL;
	if (!lookup_relation_identity_attnums(node->relid,
										  &identity_attnums,
										  &nidentity_attnums,
										  mcxt))
		return NULL;

	memset(&fetch_node, 0, sizeof(fetch_node));
	fetch_node.kind = GRAPHQL_PLAN_ROOT;
	fetch_node.field_name = (typeInfo != NULL && typeInfo->graphql_name != NULL)
		? typeInfo->graphql_name
		: node->field_name;
	fetch_node.response_name = fetch_node.field_name;
	fetch_node.relid = node->relid;
	fetch_node.row_filter = node->row_filter;
	fetch_node.mutation_where = build_identity_where_value(node->relid,
														   identity_attnums,
														   nidentity_attnums,
														   seed_objects,
														   nseed_objects,
														   mcxt,
														   error_message);
	if (fetch_node.mutation_where == NULL)
		return NULL;
	fetch_node.children = node->children;

	return execute_node_rows_planned(&fetch_node, nobjects,
									 false, NULL, 0, NULL, 0,
									 mcxt, error_message);
}

static GraphQLValue *
datum_to_graphql_value(Datum value,
						Oid type_id,
						bool isnull,
						MemoryContext mcxt,
						char **error_message)
{
	GraphQLValue *out;
	char	   *text;

	if (isnull)
	{
		out = MemoryContextAllocZero(mcxt, sizeof(GraphQLValue));
		out->kind = GRAPHQL_VALUE_NULL;
		return out;
	}

	text = datum_key_text(value, type_id, false);
	out = MemoryContextAllocZero(mcxt, sizeof(GraphQLValue));
	switch (type_id)
	{
		case INT2OID:
		case INT4OID:
		case INT8OID:
			out->kind = GRAPHQL_VALUE_INT;
			out->int_value = strtoll(text, NULL, 10);
			return out;
		case FLOAT4OID:
		case FLOAT8OID:
		case NUMERICOID:
			out->kind = GRAPHQL_VALUE_FLOAT;
			out->float_value = strtod(text, NULL);
			return out;
		case BOOLOID:
			out->kind = GRAPHQL_VALUE_BOOL;
			out->bool_value = (strcmp(text, "t") == 0 || strcmp(text, "true") == 0);
			return out;
		default:
			out->kind = GRAPHQL_VALUE_STRING;
			out->string_value = MemoryContextStrdup(mcxt, text);
			return out;
	}

	if (error_message != NULL)
		*error_message = pstrdup("GraphQL execution error: unsupported nested write datum conversion");
	return NULL;
}

static Jsonb *
build_mutation_result_json(const GraphQLPlanNode *node,
						   uint64 affected_rows,
						   GraphQLExecObject **objects,
						   int nobjects,
						   MemoryContext mcxt)
{
	JsonbInState state;
	JsonbValue	key;
	JsonbValue	numv;
	int			i;

	memset(&state, 0, sizeof(state));
	state.outcontext = mcxt;

	pushJsonbValue(&state, WJB_BEGIN_OBJECT, NULL);

	if (node->mutation_return_affected_rows)
	{
		key.type = jbvString;
		key.val.string.val = "affected_rows";
		key.val.string.len = strlen("affected_rows");
		pushJsonbValue(&state, WJB_KEY, &key);
		numv.type = jbvNumeric;
		numv.val.numeric = DatumGetNumeric(DirectFunctionCall1(int8_numeric,
															   Int64GetDatum((int64) affected_rows)));
		pushJsonbValue(&state, WJB_VALUE, &numv);
	}

	if (node->children != NIL)
	{
		key.type = jbvString;
		key.val.string.val = "returning";
		key.val.string.len = strlen("returning");
		pushJsonbValue(&state, WJB_KEY, &key);
		pushJsonbValue(&state, WJB_BEGIN_ARRAY, NULL);
		for (i = 0; i < nobjects; i++)
			append_jsonb_exec_object(&state, objects[i]);
		pushJsonbValue(&state, WJB_END_ARRAY, NULL);
	}

	pushJsonbValue(&state, WJB_END_OBJECT, NULL);
	return JsonbValueToJsonb(state.result);
}

static void
add_projection_column(GraphQLProjection *projection,
					  Oid relid,
					  AttrNumber attnum,
					  const char *response_name,
					  bool emit,
					  MemoryContext mcxt)
{
	int			i;
	GraphQLProjectionColumn *column;

	for (i = 0; i < projection->ncolumns; i++)
	{
		column = &projection->columns[i];

		if (column->attnum != attnum)
			continue;
		if (emit)
		{
			column->emit = true;
			if (column->response_name == NULL && response_name != NULL)
				column->response_name = MemoryContextStrdup(mcxt, response_name);
		}
		return;
	}

	if (projection->ncolumns >= projection->capacity)
	{
		projection->capacity = (projection->capacity == 0) ? 8 : projection->capacity * 2;
		projection->columns = (GraphQLProjectionColumn *)
			(projection->columns == NULL
			 ? MemoryContextAlloc(mcxt,
								  sizeof(GraphQLProjectionColumn) * projection->capacity)
			 : repalloc(projection->columns,
						sizeof(GraphQLProjectionColumn) * projection->capacity));
	}

	column = &projection->columns[projection->ncolumns++];
	column->attnum = attnum;
	column->response_name = (response_name != NULL)
		? MemoryContextStrdup(mcxt, response_name) : NULL;
	column->type_id = get_atttype(relid, attnum);
	column->emit = emit;
}

static char *
build_object_join_key(GraphQLExecObject *object,
					   const AttrNumber *attnums,
					   int nattnums)
{
	StringInfoData buf;
	int			i;

	if (attnums == NULL || nattnums <= 0)
		return NULL;

	initStringInfo(&buf);
	for (i = 0; i < nattnums; i++)
	{
		GraphQLExecFieldValue *field = find_exec_field(object, attnums[i]);
		char	   *piece;

		if (field == NULL || field->isnull)
		{
			pfree(buf.data);
			return NULL;
		}
		piece = datum_key_text(field->value, field->type_id, false);
		if (i > 0)
			appendStringInfoString(&buf, "\x1f");
		appendStringInfoString(&buf, piece);
	}

	return buf.data;
}

static int
compare_relationship_match_entries(const void *a, const void *b)
{
	const GraphQLRelationshipMatchEntry *left = a;
	const GraphQLRelationshipMatchEntry *right = b;

	if (left->key_text == NULL && right->key_text == NULL)
		return 0;
	if (left->key_text == NULL)
		return -1;
	if (right->key_text == NULL)
		return 1;
	return strcmp(left->key_text, right->key_text);
}

static GraphQLExecRelationshipValue *
find_relationship_match(GraphQLRelationshipMatchEntry *entries,
						  int nentries,
						  const char *key_text)
{
	int			low = 0;
	int			high = nentries - 1;

	if (entries == NULL || nentries <= 0 || key_text == NULL)
		return NULL;

	while (low <= high)
	{
		int			mid = low + ((high - low) / 2);
		int			cmp = strcmp(entries[mid].key_text, key_text);

		if (cmp == 0)
			return entries[mid].relationship;
		if (cmp < 0)
			low = mid + 1;
		else
			high = mid - 1;
	}

	return NULL;
}

static char *
trim_in_place(char *value)
{
	char	   *end;

	while (*value != '\0' && isspace((unsigned char) *value))
		value++;

	end = value + strlen(value);
	while (end > value && isspace((unsigned char) *(end - 1)))
		end--;
	*end = '\0';
	return value;
}

static bool
split_row_filter_clauses(const char *predicate,
						 List **clauses,
						 MemoryContext mcxt)
{
	char	   *copy;
	char	   *cursor;
	char	   *clause_start;
	bool		in_quote = false;

	*clauses = NIL;
	copy = MemoryContextStrdup(mcxt, predicate);
	cursor = copy;
	clause_start = copy;

	while (*cursor != '\0')
	{
		if (*cursor == '\'')
			in_quote = !in_quote;
		else if (!in_quote &&
				 pg_strncasecmp(cursor, "AND", 3) == 0 &&
				 (cursor == copy || isspace((unsigned char) *(cursor - 1))) &&
				 (cursor[3] == '\0' || isspace((unsigned char) cursor[3])))
		{
			*cursor = '\0';
			*clauses = lappend(*clauses, trim_in_place(clause_start));
			cursor += 3;
			while (*cursor != '\0' && isspace((unsigned char) *cursor))
				cursor++;
			clause_start = cursor;
			continue;
		}
		cursor++;
	}

	if (in_quote)
		return false;

	*clauses = lappend(*clauses, trim_in_place(clause_start));
	return true;
}

static char *
resolve_row_filter_rhs(const char *rhs,
					   char **error_message)
{
	const char *setting_name = NULL;

	if (pg_strncasecmp(rhs, "current_setting", strlen("current_setting")) == 0)
	{
		const char *open = strchr(rhs, '(');
		const char *close = strrchr(rhs, ')');

		if (open == NULL || close == NULL || close <= open + 2)
		{
			if (error_message != NULL)
				*error_message = psprintf("GraphQL execution error: malformed current_setting expression \"%s\"",
										  rhs);
			return NULL;
		}

		if (*(open + 1) != '\'' || *(close - 1) != '\'')
		{
			if (error_message != NULL)
				*error_message = psprintf("GraphQL execution error: current_setting must use a quoted setting name in \"%s\"",
										  rhs);
			return NULL;
		}

		setting_name = pnstrdup(open + 2, (close - 1) - (open + 2));
		return pstrdup(GetConfigOptionByName(setting_name, NULL, false));
	}

	if (rhs[0] == '\'' && rhs[strlen(rhs) - 1] == '\'')
		return pnstrdup(rhs + 1, strlen(rhs) - 2);

	return pstrdup(rhs);
}

static char *
datum_key_text(Datum value, Oid type_id, bool isnull)
{
	Oid			outfunc;
	bool		isvarlena;

	if (isnull)
		return NULL;
	getTypeOutputInfo(type_id, &outfunc, &isvarlena);
	return OidOutputFunctionCall(outfunc, value);
}

static GraphQLExecFieldValue *
find_exec_field(GraphQLExecObject *object, AttrNumber attnum)
{
	int			i;

	for (i = 0; i < object->nfields; i++)
	{
		if (object->fields[i].attnum == attnum)
			return &object->fields[i];
	}
	return NULL;
}

static GraphQLExecRelationshipValue *
find_exec_relationship(GraphQLExecObject *object, const char *field_name)
{
	int			i;

	for (i = 0; i < object->nrelationships; i++)
	{
		if (strcmp(object->relationships[i].field_name, field_name) == 0)
			return &object->relationships[i];
	}
	return NULL;
}

static void
sort_exec_objects_by_identity(Oid relid,
							  GraphQLExecObject **objects,
							  int nobjects,
							  MemoryContext mcxt)
{
	AttrNumber *identity_attnums = NULL;
	int			nidentity_attnums = 0;
	char	  **keys;
	int			i;

	if (objects == NULL || nobjects < 2)
		return;
	if (!lookup_relation_identity_attnums(relid, &identity_attnums,
										  &nidentity_attnums, mcxt))
		return;

	keys = MemoryContextAlloc(mcxt, sizeof(char *) * nobjects);
	for (i = 0; i < nobjects; i++)
		keys[i] = build_object_join_key(objects[i], identity_attnums, nidentity_attnums);

	for (i = 1; i < nobjects; i++)
	{
		GraphQLExecObject *object = objects[i];
		char	   *key = keys[i];
		int			j = i - 1;

		while (j >= 0)
		{
			int cmp;

			if (keys[j] == NULL && key == NULL)
				cmp = 0;
			else if (keys[j] == NULL)
				cmp = 1;
			else if (key == NULL)
				cmp = -1;
			else
				cmp = strcmp(keys[j], key);
			if (cmp <= 0)
				break;

			objects[j + 1] = objects[j];
			keys[j + 1] = keys[j];
			j--;
		}

		objects[j + 1] = object;
		keys[j + 1] = key;
	}
}

static void
release_exec_object_transients(GraphQLExecObject *object)
{
	int			i;

	if (object == NULL)
		return;

	for (i = 0; i < object->nfields; i++)
	{
		GraphQLExecFieldValue *field = &object->fields[i];

		if (field->emit || field->isnull)
			continue;
		if (!get_typbyval(field->type_id) && DatumGetPointer(field->value) != NULL)
			pfree(DatumGetPointer(field->value));
		field->value = (Datum) 0;
		field->isnull = true;
	}
}

static void
release_exec_object_transients_array(GraphQLExecObject **objects, int nobjects)
{
	int			i;

	if (objects == NULL)
		return;

	for (i = 0; i < nobjects; i++)
		release_exec_object_transients(objects[i]);
}

static void
append_jsonb_exec_object(JsonbInState *state, GraphQLExecObject *object)
{
	int			i;

	pushJsonbValue(state, WJB_BEGIN_OBJECT, NULL);
	for (i = 0; i < object->nfields; i++)
	{
		JsonbValue	key;

		if (!object->fields[i].emit)
			continue;

		key.type = jbvString;
		key.val.string.val = object->fields[i].response_name;
		key.val.string.len = strlen(object->fields[i].response_name);
		pushJsonbValue(state, WJB_KEY, &key);
		append_jsonb_field_value(state, &object->fields[i]);
	}
	for (i = 0; i < object->nrelationships; i++)
	{
		JsonbValue	key;
		int			j;

		key.type = jbvString;
		key.val.string.val = object->relationships[i].field_name;
		key.val.string.len = strlen(object->relationships[i].field_name);
		pushJsonbValue(state, WJB_KEY, &key);

		if (object->relationships[i].is_array)
		{
			pushJsonbValue(state, WJB_BEGIN_ARRAY, NULL);
			for (j = 0; j < object->relationships[i].nitems; j++)
				append_jsonb_exec_object(state, object->relationships[i].items[j]);
			pushJsonbValue(state, WJB_END_ARRAY, NULL);
		}
		else if (object->relationships[i].nitems > 0)
			append_jsonb_exec_object(state, object->relationships[i].items[0]);
		else
		{
			JsonbValue	nullv;

			nullv.type = jbvNull;
			pushJsonbValue(state, WJB_VALUE, &nullv);
		}
	}
	pushJsonbValue(state, WJB_END_OBJECT, NULL);
}

static void
append_jsonb_exec_result(JsonbInState *state, GraphQLExecNodeResult *result)
{
	int			i;

	if (result->is_json_value)
	{
		if (result->json_value == NULL)
			jsonb_put_null(state);
		else
			append_jsonb_copy(state, result->json_value);
		return;
	}

	pushJsonbValue(state, WJB_BEGIN_ARRAY, NULL);
	for (i = 0; i < result->nobjects; i++)
		append_jsonb_exec_object(state, result->objects[i]);
	pushJsonbValue(state, WJB_END_ARRAY, NULL);
}

static void
append_jsonb_field_value(JsonbInState *state, GraphQLExecFieldValue *field)
{
	JsonTypeCategory category;
	Oid			outfuncoid;
	Jsonb	   *jsonb;
	JsonbValue	value;

	if (field->isnull)
	{
		value.type = jbvNull;
		pushJsonbValue(state, WJB_VALUE, &value);
		return;
	}

	switch (field->type_id)
	{
		case BOOLOID:
			value.type = jbvBool;
			value.val.boolean = DatumGetBool(field->value);
			pushJsonbValue(state, WJB_VALUE, &value);
			return;
		case INT2OID:
		{
			value.type = jbvNumeric;
			value.val.numeric = DatumGetNumeric(DirectFunctionCall1(int2_numeric,
																   field->value));
			pushJsonbValue(state, WJB_VALUE, &value);
			return;
		}
		case INT4OID:
		{
			value.type = jbvNumeric;
			value.val.numeric = DatumGetNumeric(DirectFunctionCall1(int4_numeric,
																   field->value));
			pushJsonbValue(state, WJB_VALUE, &value);
			return;
		}
		case INT8OID:
		{
			value.type = jbvNumeric;
			value.val.numeric = DatumGetNumeric(DirectFunctionCall1(int8_numeric,
																   field->value));
			pushJsonbValue(state, WJB_VALUE, &value);
			return;
		}
		case TEXTOID:
		{
			text	   *txt = DatumGetTextPP(field->value);

			value.type = jbvString;
			value.val.string.val = VARDATA_ANY(txt);
			value.val.string.len = VARSIZE_ANY_EXHDR(txt);
			pushJsonbValue(state, WJB_VALUE, &value);
			return;
		}
		default:
			break;
	}

	json_categorize_type(field->type_id, true, &category, &outfuncoid);
	jsonb = DatumGetJsonbP(datum_to_jsonb(field->value, category, outfuncoid));
	JsonbToJsonbValue(jsonb, &value);
	pushJsonbValue(state, WJB_VALUE, &value);
}

static void
append_jsonb_copy(JsonbInState *state, Jsonb *source)
{
	JsonbValue	value;

	if (source == NULL)
	{
		jsonb_put_null(state);
		return;
	}

	JsonbToJsonbValue(source, &value);
	pushJsonbValue(state, WJB_VALUE, &value);
}

static void
jsonb_put_key(JsonbInState *state, const char *key)
{
	JsonbValue	json_key;

	json_key.type = jbvString;
	json_key.val.string.val = (char *) key;
	json_key.val.string.len = strlen(key);
	pushJsonbValue(state, WJB_KEY, &json_key);
}

static void
jsonb_put_null(JsonbInState *state)
{
	JsonbValue	value;

	value.type = jbvNull;
	pushJsonbValue(state, WJB_VALUE, &value);
}

static void
jsonb_put_bool(JsonbInState *state, bool value)
{
	JsonbValue	json_value;

	json_value.type = jbvBool;
	json_value.val.boolean = value;
	pushJsonbValue(state, WJB_VALUE, &json_value);
}

static void
jsonb_put_string(JsonbInState *state, const char *value)
{
	JsonbValue	json_value;

	if (value == NULL)
	{
		jsonb_put_null(state);
		return;
	}

	json_value.type = jbvString;
	json_value.val.string.val = (char *) value;
	json_value.val.string.len = strlen(value);
	pushJsonbValue(state, WJB_VALUE, &json_value);
}

static GraphQLTypeInfo *
find_type_by_graphql_name(const GraphQLSchema *schema, const char *type_name)
{
	ListCell   *lc;

	foreach(lc, schema->types)
	{
		GraphQLTypeInfo *typeInfo = lfirst(lc);

		if (strcmp(typeInfo->graphql_name, type_name) == 0)
			return typeInfo;
	}

	return NULL;
}

static GraphQLTypeInfo *
find_type_by_relid_local(const GraphQLSchema *schema, Oid relid)
{
	ListCell   *lc;

	foreach(lc, schema->types)
	{
		GraphQLTypeInfo *typeInfo = lfirst(lc);

		if (typeInfo->relid == relid)
			return typeInfo;
	}

	return NULL;
}

static GraphQLNamedTypeInfo *
find_named_type_by_graphql_name(const GraphQLSchema *schema, const char *type_name)
{
	ListCell   *lc;

	foreach(lc, schema->named_types)
	{
		GraphQLNamedTypeInfo *typeInfo = lfirst(lc);

		if (strcmp(typeInfo->graphql_name, type_name) == 0)
			return typeInfo;
	}

	return NULL;
}

static GraphQLInputObjectInfo *
find_input_object_by_graphql_name(const GraphQLSchema *schema, const char *type_name)
{
	ListCell   *lc;

	foreach(lc, schema->input_objects)
	{
		GraphQLInputObjectInfo *inputObject = lfirst(lc);

		if (strcmp(inputObject->graphql_name, type_name) == 0)
			return inputObject;
	}

	return NULL;
}

static bool
selected_field_has_true_argument(const GraphQLField *field, const char *argument_name)
{
	ListCell   *lc;

	if (field == NULL)
		return false;

	foreach(lc, field->arguments)
	{
		GraphQLArgument *argument = lfirst(lc);

		if (strcmp(argument->name, argument_name) != 0)
			continue;
		return argument->value != NULL &&
			argument->value->kind == GRAPHQL_VALUE_BOOL &&
			argument->value->bool_value;
	}

	return false;
}

static const char *
introspection_named_type_kind(const GraphQLSchema *schema, const char *type_name)
{
	GraphQLTypeInfo *typeInfo;
	GraphQLInputObjectInfo *inputObject;
	GraphQLNamedTypeInfo *namedType;
	GraphQLTypeInfo *base_type = NULL;

	if (type_name == NULL)
		return NULL;
	if (is_builtin_scalar_type_name(type_name))
		return "SCALAR";
	if (strcmp(type_name, "__TypeKind") == 0 ||
		strcmp(type_name, "__DirectiveLocation") == 0)
		return "ENUM";
	if (strcmp(type_name, "Query") == 0 ||
		strcmp(type_name, "Mutation") == 0 ||
		strcmp(type_name, "Subscription") == 0 ||
		strncmp(type_name, "__", 2) == 0)
		return "OBJECT";
	if (is_synthetic_mutation_response_type(schema, type_name, &base_type))
		return "OBJECT";
	if (is_synthetic_aggregate_type(schema, type_name, &base_type))
		return "OBJECT";

	typeInfo = find_type_by_graphql_name(schema, type_name);
	if (typeInfo != NULL)
		return "OBJECT";

	inputObject = find_input_object_by_graphql_name(schema, type_name);
	if (inputObject != NULL)
		return "INPUT_OBJECT";

	namedType = find_named_type_by_graphql_name(schema, type_name);
	if (namedType == NULL)
		return NULL;

	switch (namedType->mapping_kind)
	{
		case GRAPHQL_TYPE_ENUM:
			return "ENUM";
		case GRAPHQL_TYPE_COMPOSITE:
			return "OBJECT";
		case GRAPHQL_TYPE_ARRAY:
			return "LIST";
		case GRAPHQL_TYPE_JSON:
		case GRAPHQL_TYPE_RANGE:
		case GRAPHQL_TYPE_SCALAR:
		case GRAPHQL_TYPE_UNKNOWN:
		default:
			return "SCALAR";
	}
}

static bool
is_synthetic_mutation_response_type(const GraphQLSchema *schema,
									const char *type_name,
									GraphQLTypeInfo **base_type_out)
{
	static const char *suffix = "_mutation_response";
	Size		type_name_len;
	Size		suffix_len = strlen(suffix);
	char	   *base_name;
	GraphQLTypeInfo *typeInfo;

	if (base_type_out != NULL)
		*base_type_out = NULL;
	if (type_name == NULL)
		return false;

	type_name_len = strlen(type_name);
	if (type_name_len <= suffix_len ||
		strcmp(type_name + (type_name_len - suffix_len), suffix) != 0)
		return false;

	base_name = pnstrdup(type_name, type_name_len - suffix_len);
	typeInfo = find_type_by_graphql_name(schema, base_name);
	pfree(base_name);
	if (typeInfo == NULL)
		return false;

	if (base_type_out != NULL)
		*base_type_out = typeInfo;
	return true;
}

static bool
is_synthetic_aggregate_type(const GraphQLSchema *schema,
							const char *type_name,
							GraphQLTypeInfo **base_type_out)
{
	static const char *suffix = "_aggregate";
	Size		type_name_len;
	Size		suffix_len = strlen(suffix);
	char	   *base_name;
	GraphQLTypeInfo *typeInfo;

	if (base_type_out != NULL)
		*base_type_out = NULL;
	if (type_name == NULL)
		return false;

	type_name_len = strlen(type_name);
	if (type_name_len <= suffix_len ||
		strcmp(type_name + (type_name_len - suffix_len), suffix) != 0)
		return false;

	base_name = pnstrdup(type_name, type_name_len - suffix_len);
	typeInfo = find_type_by_graphql_name(schema, base_name);
	pfree(base_name);
	if (typeInfo == NULL)
		return false;

	if (base_type_out != NULL)
		*base_type_out = typeInfo;
	return true;
}

static Jsonb *
build_type_reference_json(const GraphQLSchema *schema,
						  const char *type_name,
						  bool not_null,
						  List *selection_set,
						  MemoryContext mcxt)
{
	JsonbInState state;
	char	   *inner_name = NULL;
	int			inner_len = 0;
	const char *kind;
	Jsonb	   *of_type_json = NULL;

	memset(&state, 0, sizeof(state));
	state.outcontext = mcxt;

	if (not_null)
		of_type_json = build_type_reference_json(schema, type_name, false,
												 selection_set, mcxt);
	else if (type_name != NULL && type_name[0] == '[')
	{
		const char *end = strrchr(type_name, ']');

		if (end != NULL && end > type_name + 1)
		{
			inner_len = end - (type_name + 1);
			inner_name = pnstrdup(type_name + 1, inner_len);
			of_type_json = build_type_reference_json(schema, inner_name, false,
													 selection_set, mcxt);
		}
	}

	pushJsonbValue(&state, WJB_BEGIN_OBJECT, NULL);
	foreach_node(GraphQLField, field, selection_set)
	{
		jsonb_put_key(&state, field->alias ? field->alias : field->name);

		if (strcmp(field->name, "kind") == 0)
		{
			if (not_null)
				jsonb_put_string(&state, "NON_NULL");
			else if (type_name != NULL && type_name[0] == '[')
				jsonb_put_string(&state, "LIST");
			else
			{
				kind = introspection_named_type_kind(schema, type_name);
				jsonb_put_string(&state, kind);
			}
		}
		else if (strcmp(field->name, "name") == 0)
		{
			if (not_null || (type_name != NULL && type_name[0] == '['))
				jsonb_put_null(&state);
			else
				jsonb_put_string(&state, type_name);
		}
		else if (strcmp(field->name, "ofType") == 0)
		{
			if (of_type_json == NULL)
				jsonb_put_null(&state);
			else
				append_jsonb_copy(&state, of_type_json);
		}
		else
			jsonb_put_null(&state);
	}
	pushJsonbValue(&state, WJB_END_OBJECT, NULL);
	if (inner_name != NULL)
		pfree(inner_name);
	return JsonbValueToJsonb(state.result);
}

static Jsonb *
build_query_type_json(const GraphQLSchema *schema,
					  List *selection_set,
					  MemoryContext mcxt)
{
	return build_introspection_named_type_json(schema, "Query", selection_set, mcxt, NULL);
}

static Jsonb *
build_mutation_type_json(const GraphQLSchema *schema,
						 List *selection_set,
						 MemoryContext mcxt)
{
	return build_introspection_named_type_json(schema, "Mutation", selection_set, mcxt, NULL);
}

static Jsonb *
build_subscription_type_json(const GraphQLSchema *schema,
							 List *selection_set,
							 MemoryContext mcxt)
{
	return build_introspection_named_type_json(schema, "Subscription", selection_set, mcxt, NULL);
}

static Jsonb *
build_directives_json(List *selection_set, MemoryContext mcxt)
{
	JsonbInState state;
	static const char *const include_locations[] = {"FIELD", "FRAGMENT_SPREAD", "INLINE_FRAGMENT"};
	static const char *const skip_locations[] = {"FIELD", "FRAGMENT_SPREAD", "INLINE_FRAGMENT"};
	static const char *const deprecated_locations[] = {"FIELD_DEFINITION", "ARGUMENT_DEFINITION", "INPUT_FIELD_DEFINITION", "ENUM_VALUE"};
	static const char *const specified_by_locations[] = {"SCALAR"};
	static const char *const one_of_locations[] = {"INPUT_OBJECT"};
	struct
	{
		const char *name;
		bool		is_repeatable;
		const char *const *locations;
		int			nlocations;
		const char *arg_name;
		const char *arg_type;
		bool		arg_not_null;
	} directives[] = {
		{"include", false, include_locations, lengthof(include_locations), "if", "Boolean", true},
		{"skip", false, skip_locations, lengthof(skip_locations), "if", "Boolean", true},
		{"deprecated", false, deprecated_locations, lengthof(deprecated_locations), "reason", "String", false},
		{"specifiedBy", false, specified_by_locations, lengthof(specified_by_locations), "url", "String", true},
		{"oneOf", false, one_of_locations, lengthof(one_of_locations), NULL, NULL, false}
	};
	int			i;

	memset(&state, 0, sizeof(state));
	state.outcontext = mcxt;
	pushJsonbValue(&state, WJB_BEGIN_ARRAY, NULL);
	for (i = 0; i < lengthof(directives); i++)
	{
		pushJsonbValue(&state, WJB_BEGIN_OBJECT, NULL);
		foreach_node(GraphQLField, field, selection_set)
		{
			jsonb_put_key(&state, field->alias ? field->alias : field->name);
			if (strcmp(field->name, "name") == 0)
				jsonb_put_string(&state, directives[i].name);
			else if (strcmp(field->name, "description") == 0)
				jsonb_put_string(&state,
								 graphql_directive_description(directives[i].name));
			else if (strcmp(field->name, "isRepeatable") == 0)
				jsonb_put_bool(&state, directives[i].is_repeatable);
			else if (strcmp(field->name, "locations") == 0)
			{
				int			j;

				pushJsonbValue(&state, WJB_BEGIN_ARRAY, NULL);
				for (j = 0; j < directives[i].nlocations; j++)
					jsonb_put_string(&state, directives[i].locations[j]);
				pushJsonbValue(&state, WJB_END_ARRAY, NULL);
			}
			else if (strcmp(field->name, "args") == 0)
			{
				pushJsonbValue(&state, WJB_BEGIN_ARRAY, NULL);
				if (directives[i].arg_name != NULL)
				{
					append_input_value_descriptor(&state, NULL, field->selection_set,
												 directives[i].arg_name,
												 directives[i].arg_type,
												 graphql_directive_arg_description(directives[i].name,
																					 directives[i].arg_name),
												 directives[i].arg_not_null,
												 strcmp(directives[i].name, "deprecated") == 0 ?
												 "\"No longer supported\"" : NULL,
												 mcxt);
				}
				pushJsonbValue(&state, WJB_END_ARRAY, NULL);
			}
			else
				jsonb_put_null(&state);
		}
		pushJsonbValue(&state, WJB_END_OBJECT, NULL);
	}
	pushJsonbValue(&state, WJB_END_ARRAY, NULL);
	return JsonbValueToJsonb(state.result);
}

static Jsonb *
build_enum_value_list_json(const GraphQLSchema *schema,
						   const char *type_name,
						   List *selection_set,
						   MemoryContext mcxt)
{
	static const char *const type_kind_values[] = {
		"SCALAR", "OBJECT", "INTERFACE", "UNION",
		"ENUM", "INPUT_OBJECT", "LIST", "NON_NULL"
	};
	static const char *const directive_location_values[] = {
		"QUERY", "MUTATION", "SUBSCRIPTION", "FIELD",
		"FRAGMENT_DEFINITION", "FRAGMENT_SPREAD", "INLINE_FRAGMENT",
		"VARIABLE_DEFINITION", "SCHEMA", "SCALAR", "OBJECT",
		"FIELD_DEFINITION", "ARGUMENT_DEFINITION", "INTERFACE",
		"UNION", "ENUM", "ENUM_VALUE", "INPUT_OBJECT",
		"INPUT_FIELD_DEFINITION"
	};
	const char *const *builtin_values = NULL;
	int			nbuiltin_values = 0;
	JsonbInState state;
	GraphQLNamedTypeInfo *namedType;
	ListCell   *lc;

	if (strcmp(type_name, "__TypeKind") == 0)
	{
		builtin_values = type_kind_values;
		nbuiltin_values = lengthof(type_kind_values);
	}
	else if (strcmp(type_name, "__DirectiveLocation") == 0)
	{
		builtin_values = directive_location_values;
		nbuiltin_values = lengthof(directive_location_values);
	}

	if (builtin_values != NULL)
	{
		int			i;

		memset(&state, 0, sizeof(state));
		state.outcontext = mcxt;
		pushJsonbValue(&state, WJB_BEGIN_ARRAY, NULL);
		for (i = 0; i < nbuiltin_values; i++)
		{
			pushJsonbValue(&state, WJB_BEGIN_OBJECT, NULL);
			foreach_node(GraphQLField, field, selection_set)
			{
				jsonb_put_key(&state, field->alias ? field->alias : field->name);
				if (strcmp(field->name, "name") == 0)
					jsonb_put_string(&state, builtin_values[i]);
				else if (strcmp(field->name, "description") == 0)
					jsonb_put_string(&state, "Built-in GraphQL enum value.");
				else if (strcmp(field->name, "isDeprecated") == 0)
					jsonb_put_bool(&state, false);
				else
					jsonb_put_null(&state);
			}
			pushJsonbValue(&state, WJB_END_OBJECT, NULL);
		}
		pushJsonbValue(&state, WJB_END_ARRAY, NULL);
		return JsonbValueToJsonb(state.result);
	}

	namedType = find_named_type_by_graphql_name(schema, type_name);
	if (namedType == NULL || namedType->mapping_kind != GRAPHQL_TYPE_ENUM)
		return NULL;

	memset(&state, 0, sizeof(state));
	state.outcontext = mcxt;
	pushJsonbValue(&state, WJB_BEGIN_ARRAY, NULL);
	foreach(lc, namedType->enum_values)
	{
		GraphQLEnumValueInfo *enumValue = lfirst(lc);
			pushJsonbValue(&state, WJB_BEGIN_OBJECT, NULL);
		foreach_node(GraphQLField, field, selection_set)
		{
			jsonb_put_key(&state, field->alias ? field->alias : field->name);
			if (strcmp(field->name, "name") == 0)
				jsonb_put_string(&state, enumValue->label);
			else if (strcmp(field->name, "description") == 0)
				jsonb_put_string(&state, enumValue->description);
			else if (strcmp(field->name, "isDeprecated") == 0)
				jsonb_put_bool(&state, false);
			else
				jsonb_put_null(&state);
		}
		pushJsonbValue(&state, WJB_END_OBJECT, NULL);
	}
	pushJsonbValue(&state, WJB_END_ARRAY, NULL);
	return JsonbValueToJsonb(state.result);
}

static Jsonb *
build_input_field_list_json(const GraphQLSchema *schema,
							const char *type_name,
							List *selection_set,
							MemoryContext mcxt)
{
	JsonbInState state;
	GraphQLInputObjectInfo *inputObject;
	ListCell   *lc;

	inputObject = find_input_object_by_graphql_name(schema, type_name);
	if (inputObject == NULL)
		return NULL;

	memset(&state, 0, sizeof(state));
	state.outcontext = mcxt;
	pushJsonbValue(&state, WJB_BEGIN_ARRAY, NULL);
	foreach(lc, inputObject->fields)
	{
		GraphQLInputFieldInfo *fieldInfo = lfirst(lc);
			pushJsonbValue(&state, WJB_BEGIN_OBJECT, NULL);
		foreach_node(GraphQLField, field, selection_set)
		{
			jsonb_put_key(&state, field->alias ? field->alias : field->name);
			if (strcmp(field->name, "name") == 0)
				jsonb_put_string(&state, fieldInfo->field_name);
			else if (strcmp(field->name, "description") == 0)
				jsonb_put_string(&state, fieldInfo->description);
			else if (strcmp(field->name, "type") == 0)
				append_jsonb_copy(&state,
								  build_type_reference_json(schema,
														 fieldInfo->graphql_type_name,
														 fieldInfo->not_null,
														 field->selection_set,
														 mcxt));
			else if (strcmp(field->name, "defaultValue") == 0)
				jsonb_put_string(&state, fieldInfo->default_value);
			else if (strcmp(field->name, "isDeprecated") == 0)
				jsonb_put_bool(&state, false);
			else
				jsonb_put_null(&state);
		}
		pushJsonbValue(&state, WJB_END_OBJECT, NULL);
	}
	pushJsonbValue(&state, WJB_END_ARRAY, NULL);
	return JsonbValueToJsonb(state.result);
}

static Jsonb *
build_field_list_json(const GraphQLSchema *schema,
					  const char *type_name,
					  List *selection_set,
					  bool include_deprecated,
					  MemoryContext mcxt)
{
	JsonbInState state;
	GraphQLTypeInfo *typeInfo;
	GraphQLTypeInfo *base_mutation_type = NULL;
	ListCell   *lc;

	typeInfo = find_type_by_graphql_name(schema, type_name);
	memset(&state, 0, sizeof(state));
	state.outcontext = mcxt;
	pushJsonbValue(&state, WJB_BEGIN_ARRAY, NULL);

	if (strcmp(type_name, "Query") == 0)
	{
		foreach(lc, schema->types)
		{
			GraphQLTypeInfo *rootType = lfirst(lc);

			pushJsonbValue(&state, WJB_BEGIN_OBJECT, NULL);
			foreach_node(GraphQLField, field, selection_set)
			{
				jsonb_put_key(&state, field->alias ? field->alias : field->name);
				if (strcmp(field->name, "name") == 0)
					jsonb_put_string(&state, rootType->graphql_name);
				else if (strcmp(field->name, "description") == 0)
					jsonb_put_string(&state,
									 graphql_root_field_description("Query",
																 rootType->graphql_name));
				else if (strcmp(field->name, "args") == 0)
				{
					pushJsonbValue(&state, WJB_BEGIN_ARRAY, NULL);
					append_input_value_descriptor(&state, schema, field->selection_set,
												 "where",
												 psprintf("%s_bool_exp", rootType->graphql_name),
												 graphql_query_arg_description(rootType->graphql_name, "where"),
												 false, NULL, mcxt);
					append_input_value_descriptor(&state, schema, field->selection_set,
												 "order_by",
												 psprintf("[%s_order_by]", rootType->graphql_name),
												 graphql_query_arg_description(rootType->graphql_name, "order_by"),
												 false, NULL, mcxt);
					append_input_value_descriptor(&state, schema, field->selection_set,
												 "limit",
												 "Int",
												 graphql_query_arg_description(rootType->graphql_name, "limit"),
												 false, NULL, mcxt);
					append_input_value_descriptor(&state, schema, field->selection_set,
												 "offset",
												 "Int",
												 graphql_query_arg_description(rootType->graphql_name, "offset"),
												 false, NULL, mcxt);
					pushJsonbValue(&state, WJB_END_ARRAY, NULL);
				}
				else if (strcmp(field->name, "type") == 0)
					append_jsonb_copy(&state,
									  build_type_reference_json(schema,
																psprintf("[%s]", rootType->graphql_name),
																false,
																field->selection_set,
																mcxt));
				else if (strcmp(field->name, "isDeprecated") == 0)
					jsonb_put_bool(&state, false);
				else
					jsonb_put_null(&state);
			}
			pushJsonbValue(&state, WJB_END_OBJECT, NULL);

			pushJsonbValue(&state, WJB_BEGIN_OBJECT, NULL);
			foreach_node(GraphQLField, field, selection_set)
			{
				char	   *aggregate_field_name = psprintf("%s_aggregate", rootType->graphql_name);

				jsonb_put_key(&state, field->alias ? field->alias : field->name);
				if (strcmp(field->name, "name") == 0)
					jsonb_put_string(&state, aggregate_field_name);
				else if (strcmp(field->name, "description") == 0)
					jsonb_put_string(&state,
									 graphql_root_field_description("Query",
																 aggregate_field_name));
				else if (strcmp(field->name, "args") == 0)
				{
					pushJsonbValue(&state, WJB_BEGIN_ARRAY, NULL);
					append_input_value_descriptor(&state, schema, field->selection_set,
												 "where",
												 psprintf("%s_bool_exp", rootType->graphql_name),
												 graphql_query_arg_description(aggregate_field_name, "where"),
												 false, NULL, mcxt);
					pushJsonbValue(&state, WJB_END_ARRAY, NULL);
				}
				else if (strcmp(field->name, "type") == 0)
					append_jsonb_copy(&state,
									  build_type_reference_json(schema,
																psprintf("%s_aggregate", rootType->graphql_name),
																true,
																field->selection_set,
																mcxt));
				else if (strcmp(field->name, "isDeprecated") == 0)
					jsonb_put_bool(&state, false);
				else
					jsonb_put_null(&state);
			}
			pushJsonbValue(&state, WJB_END_OBJECT, NULL);
		}

		{
			static const char *const meta_fields[] = {"__schema", "__type"};
			int			i;

			for (i = 0; i < lengthof(meta_fields); i++)
			{
				pushJsonbValue(&state, WJB_BEGIN_OBJECT, NULL);
				foreach_node(GraphQLField, field, selection_set)
				{
					jsonb_put_key(&state, field->alias ? field->alias : field->name);
					if (strcmp(field->name, "name") == 0)
						jsonb_put_string(&state, meta_fields[i]);
					else if (strcmp(field->name, "description") == 0)
						jsonb_put_string(&state,
										 graphql_root_field_description("Query",
																	 meta_fields[i]));
					else if (strcmp(field->name, "args") == 0)
					{
						pushJsonbValue(&state, WJB_BEGIN_ARRAY, NULL);
						if (strcmp(meta_fields[i], "__type") == 0)
						{
								pushJsonbValue(&state, WJB_BEGIN_OBJECT, NULL);
							foreach_node(GraphQLField, arg_field, field->selection_set)
							{
								jsonb_put_key(&state, arg_field->alias ? arg_field->alias : arg_field->name);
								if (strcmp(arg_field->name, "name") == 0)
									jsonb_put_string(&state, "name");
								else if (strcmp(arg_field->name, "description") == 0)
									jsonb_put_string(&state,
													 graphql_query_arg_description("__type",
																				  "name"));
								else if (strcmp(arg_field->name, "type") == 0)
									append_jsonb_copy(&state,
													  build_type_reference_json(schema, "String", true,
																			 arg_field->selection_set, mcxt));
								else if (strcmp(arg_field->name, "defaultValue") == 0)
									jsonb_put_null(&state);
								else if (strcmp(arg_field->name, "isDeprecated") == 0)
									jsonb_put_bool(&state, false);
								else
									jsonb_put_null(&state);
							}
							pushJsonbValue(&state, WJB_END_OBJECT, NULL);
						}
						pushJsonbValue(&state, WJB_END_ARRAY, NULL);
					}
					else if (strcmp(field->name, "type") == 0)
						append_jsonb_copy(&state,
										  build_type_reference_json(schema,
																	strcmp(meta_fields[i], "__schema") == 0 ?
																	"__Schema" : "__Type",
																	false,
																	field->selection_set,
																	mcxt));
					else if (strcmp(field->name, "isDeprecated") == 0)
						jsonb_put_bool(&state, false);
					else
						jsonb_put_null(&state);
				}
				pushJsonbValue(&state, WJB_END_OBJECT, NULL);
			}

		}
	}
	else if (strcmp(type_name, "Mutation") == 0)
	{
		foreach(lc, schema->types)
		{
			GraphQLTypeInfo *rootType = lfirst(lc);
			const char *const names[] = {"insert_", "update_", "delete_"};
			const char *graphql_type_name;
			char	   *return_type_name;
			int			i;

			graphql_type_name = rootType->graphql_name;
			return_type_name = psprintf("%s_mutation_response", graphql_type_name);

			for (i = 0; i < lengthof(names); i++)
			{
				pushJsonbValue(&state, WJB_BEGIN_OBJECT, NULL);
				foreach_node(GraphQLField, field, selection_set)
				{
					jsonb_put_key(&state, field->alias ? field->alias : field->name);
					if (strcmp(field->name, "name") == 0)
						jsonb_put_string(&state, psprintf("%s%s", names[i], graphql_type_name));
					else if (strcmp(field->name, "description") == 0)
						jsonb_put_string(&state,
										 graphql_root_field_description("Mutation",
																	 psprintf("%s%s", names[i], graphql_type_name)));
					else if (strcmp(field->name, "args") == 0)
					{
						pushJsonbValue(&state, WJB_BEGIN_ARRAY, NULL);
						if (strcmp(names[i], "insert_") == 0)
							append_input_value_descriptor(&state, schema, field->selection_set,
														 "objects",
														 psprintf("[%s_insert_input]", graphql_type_name),
														 graphql_mutation_arg_description(psprintf("%s%s", names[i], graphql_type_name),
																						  "objects"),
														 true, NULL, mcxt);
						else if (strcmp(names[i], "update_") == 0)
						{
							append_input_value_descriptor(&state, schema, field->selection_set,
														 "where",
														 psprintf("%s_bool_exp", graphql_type_name),
														 graphql_mutation_arg_description(psprintf("%s%s", names[i], graphql_type_name),
																						  "where"),
														 true, NULL, mcxt);
							append_input_value_descriptor(&state, schema, field->selection_set,
														 "set",
														 psprintf("%s_set_input", graphql_type_name),
														 graphql_mutation_arg_description(psprintf("%s%s", names[i], graphql_type_name),
																						  "set"),
														 true, NULL, mcxt);
						}
						else
							append_input_value_descriptor(&state, schema, field->selection_set,
														 "where",
														 psprintf("%s_bool_exp", graphql_type_name),
														 graphql_mutation_arg_description(psprintf("%s%s", names[i], graphql_type_name),
																						  "where"),
														 true, NULL, mcxt);
						pushJsonbValue(&state, WJB_END_ARRAY, NULL);
					}
					else if (strcmp(field->name, "type") == 0)
						append_jsonb_copy(&state,
										  build_type_reference_json(schema,
																	return_type_name,
																	true,
																	field->selection_set,
																	mcxt));
					else if (strcmp(field->name, "isDeprecated") == 0)
						jsonb_put_bool(&state, false);
					else if (strcmp(field->name, "description") == 0 ||
							 strcmp(field->name, "deprecationReason") == 0)
						jsonb_put_null(&state);
					else
						jsonb_put_null(&state);
				}
				pushJsonbValue(&state, WJB_END_OBJECT, NULL);
			}
		}
	}
	else if (strcmp(type_name, "Subscription") == 0)
	{
		foreach(lc, schema->types)
		{
			GraphQLTypeInfo *rootType = lfirst(lc);

			pushJsonbValue(&state, WJB_BEGIN_OBJECT, NULL);
			foreach_node(GraphQLField, field, selection_set)
			{
				jsonb_put_key(&state, field->alias ? field->alias : field->name);
				if (strcmp(field->name, "name") == 0)
					jsonb_put_string(&state, rootType->graphql_name);
				else if (strcmp(field->name, "description") == 0)
					jsonb_put_string(&state,
									 graphql_root_field_description("Subscription",
																 rootType->graphql_name));
				else if (strcmp(field->name, "args") == 0)
				{
					pushJsonbValue(&state, WJB_BEGIN_ARRAY, NULL);
					pushJsonbValue(&state, WJB_END_ARRAY, NULL);
				}
				else if (strcmp(field->name, "type") == 0)
					append_jsonb_copy(&state,
									  build_type_reference_json(schema,
																rootType->graphql_name,
																false,
																field->selection_set,
																mcxt));
				else if (strcmp(field->name, "isDeprecated") == 0)
					jsonb_put_bool(&state, false);
				else
					jsonb_put_null(&state);
			}
			pushJsonbValue(&state, WJB_END_OBJECT, NULL);
		}
	}
	else if (strncmp(type_name, "__", 2) == 0)
		append_meta_type_field_objects(&state, schema, type_name, selection_set, mcxt);
	else if (is_synthetic_mutation_response_type(schema, type_name, &base_mutation_type))
	{
		append_field_descriptor(&state, schema, selection_set, "affected_rows", "Int",
								"Number of rows affected by the mutation.",
								true, mcxt);
		append_field_descriptor(&state, schema, selection_set, "returning",
								psprintf("[%s]", base_mutation_type->graphql_name),
								"Rows returned by the mutation after execution.",
								true, mcxt);
	}
	else if (is_synthetic_aggregate_type(schema, type_name, &base_mutation_type))
	{
		append_field_descriptor(&state, schema, selection_set, "count", "Int",
								"Count of rows matching the aggregate filter.",
								true, mcxt);
	}
	else if (typeInfo != NULL)
	{
		foreach(lc, typeInfo->columns)
		{
			GraphQLColumnInfo *columnInfo = lfirst(lc);

			pushJsonbValue(&state, WJB_BEGIN_OBJECT, NULL);
			foreach_node(GraphQLField, field, selection_set)
			{
				jsonb_put_key(&state, field->alias ? field->alias : field->name);
				if (strcmp(field->name, "name") == 0)
					jsonb_put_string(&state, columnInfo->graphql_name);
				else if (strcmp(field->name, "description") == 0)
					jsonb_put_string(&state, columnInfo->description);
				else if (strcmp(field->name, "args") == 0)
				{
					pushJsonbValue(&state, WJB_BEGIN_ARRAY, NULL);
					pushJsonbValue(&state, WJB_END_ARRAY, NULL);
				}
				else if (strcmp(field->name, "type") == 0)
					append_jsonb_copy(&state,
									  build_type_reference_json(schema,
																columnInfo->graphql_type_name,
																columnInfo->not_null,
																field->selection_set,
																mcxt));
				else if (strcmp(field->name, "isDeprecated") == 0)
					jsonb_put_bool(&state, false);
				else
					jsonb_put_null(&state);
			}
			pushJsonbValue(&state, WJB_END_OBJECT, NULL);
		}

		foreach(lc, typeInfo->relationships)
		{
			GraphQLRelationshipInfo *relationship = lfirst(lc);
			GraphQLTypeInfo *targetType = find_type_by_relid_local(schema,
																 relationship->target_relid);
			char	   *relationship_type_name;

			if (targetType == NULL)
				continue;
			relationship_type_name = relationship->is_array ?
				psprintf("[%s]", targetType->graphql_name) :
				pstrdup(targetType->graphql_name);

			pushJsonbValue(&state, WJB_BEGIN_OBJECT, NULL);
			foreach_node(GraphQLField, field, selection_set)
			{
				jsonb_put_key(&state, field->alias ? field->alias : field->name);
				if (strcmp(field->name, "name") == 0)
					jsonb_put_string(&state, relationship->field_name);
				else if (strcmp(field->name, "description") == 0)
					jsonb_put_string(&state, relationship->description);
				else if (strcmp(field->name, "args") == 0)
				{
					pushJsonbValue(&state, WJB_BEGIN_ARRAY, NULL);
					append_input_value_descriptor(&state, schema, field->selection_set,
												 "where",
												 psprintf("%s_bool_exp", targetType->graphql_name),
												 graphql_query_arg_description(relationship->field_name, "where"),
												 false, NULL, mcxt);
					append_input_value_descriptor(&state, schema, field->selection_set,
												 "order_by",
												 psprintf("[%s_order_by]", targetType->graphql_name),
												 graphql_query_arg_description(relationship->field_name, "order_by"),
												 false, NULL, mcxt);
					append_input_value_descriptor(&state, schema, field->selection_set,
												 "limit",
												 "Int",
												 graphql_query_arg_description(relationship->field_name, "limit"),
												 false, NULL, mcxt);
					append_input_value_descriptor(&state, schema, field->selection_set,
												 "offset",
												 "Int",
												 graphql_query_arg_description(relationship->field_name, "offset"),
												 false, NULL, mcxt);
					pushJsonbValue(&state, WJB_END_ARRAY, NULL);
				}
				else if (strcmp(field->name, "type") == 0)
					append_jsonb_copy(&state,
									  build_type_reference_json(schema,
																relationship_type_name,
																false,
																field->selection_set,
																mcxt));
				else if (strcmp(field->name, "isDeprecated") == 0)
					jsonb_put_bool(&state, false);
				else
					jsonb_put_null(&state);
			}
			pushJsonbValue(&state, WJB_END_OBJECT, NULL);
		}
	}

	pushJsonbValue(&state, WJB_END_ARRAY, NULL);
	return JsonbValueToJsonb(state.result);
}

static Jsonb *
build_schema_types_json(const GraphQLSchema *schema,
						List *selection_set,
						MemoryContext mcxt,
						char **error_message)
{
	JsonbInState state;
	static const char *const builtin_scalars[] = {
		"Boolean", "Int", "Float", "String", "ID", "BigInt"
	};
	static const char *const meta_types[] = {
		"__Schema", "__Type", "__Field", "__InputValue",
		"__EnumValue", "__Directive", "__TypeKind", "__DirectiveLocation"
	};
	ListCell   *lc;
	int			i;

	(void) error_message;
	memset(&state, 0, sizeof(state));
	state.outcontext = mcxt;
	pushJsonbValue(&state, WJB_BEGIN_ARRAY, NULL);

	append_named_type_selection_object(&state, schema, "Query",
									   selection_set, mcxt);
	append_named_type_selection_object(&state, schema, "Mutation",
									   selection_set, mcxt);
	append_named_type_selection_object(&state, schema, "Subscription",
									   selection_set, mcxt);

	for (i = 0; i < lengthof(builtin_scalars); i++)
		append_named_type_selection_object(&state, schema, builtin_scalars[i],
										   selection_set, mcxt);

	foreach(lc, schema->types)
	{
		GraphQLTypeInfo *typeInfo = lfirst(lc);

		append_named_type_selection_object(&state, schema, typeInfo->graphql_name,
										   selection_set, mcxt);
		append_named_type_selection_object(&state, schema,
										   psprintf("%s_mutation_response",
													typeInfo->graphql_name),
										   selection_set, mcxt);
		append_named_type_selection_object(&state, schema,
										   psprintf("%s_aggregate",
													typeInfo->graphql_name),
										   selection_set, mcxt);
	}

	foreach(lc, schema->named_types)
	{
		GraphQLNamedTypeInfo *namedType = lfirst(lc);

		append_named_type_selection_object(&state, schema, namedType->graphql_name,
										   selection_set, mcxt);
	}

	foreach(lc, schema->input_objects)
	{
		GraphQLInputObjectInfo *inputObject = lfirst(lc);

		append_named_type_selection_object(&state, schema, inputObject->graphql_name,
										   selection_set, mcxt);
	}

	for (i = 0; i < lengthof(meta_types); i++)
		append_named_type_selection_object(&state, schema, meta_types[i],
										   selection_set, mcxt);

	pushJsonbValue(&state, WJB_END_ARRAY, NULL);
	return JsonbValueToJsonb(state.result);
}

static void
append_named_type_selection_object(JsonbInState *state,
								   const GraphQLSchema *schema,
								   const char *type_name,
								   List *selection_set,
								   MemoryContext mcxt)
{
	const char *kind;

	kind = introspection_named_type_kind(schema, type_name);
	if (kind == NULL)
		return;

	pushJsonbValue(state, WJB_BEGIN_OBJECT, NULL);
	foreach_node(GraphQLField, field, selection_set)
	{
		jsonb_put_key(state, field->alias ? field->alias : field->name);
		if (strcmp(field->name, "kind") == 0)
			jsonb_put_string(state, kind);
		else if (strcmp(field->name, "name") == 0)
			jsonb_put_string(state, type_name);
		else if (strcmp(field->name, "description") == 0)
			jsonb_put_string(state, graphql_type_description(schema, type_name));
		else if (strcmp(field->name, "fields") == 0)
		{
			if (strcmp(kind, "OBJECT") == 0)
				append_jsonb_copy(state,
								  build_field_list_json(schema, type_name,
														field->selection_set,
														selected_field_has_true_argument(field, "includeDeprecated"),
														mcxt));
			else
				jsonb_put_null(state);
		}
		else if (strcmp(field->name, "inputFields") == 0)
		{
			Jsonb	   *json = build_input_field_list_json(schema, type_name,
														field->selection_set, mcxt);

			if (json == NULL)
				jsonb_put_null(state);
			else
				append_jsonb_copy(state, json);
		}
		else if (strcmp(field->name, "interfaces") == 0 ||
				 strcmp(field->name, "possibleTypes") == 0)
		{
			pushJsonbValue(state, WJB_BEGIN_ARRAY, NULL);
			pushJsonbValue(state, WJB_END_ARRAY, NULL);
		}
		else if (strcmp(field->name, "enumValues") == 0)
		{
			Jsonb	   *json = build_enum_value_list_json(schema, type_name,
													field->selection_set, mcxt);

			if (json == NULL)
				jsonb_put_null(state);
			else
				append_jsonb_copy(state, json);
		}
		else if (strcmp(field->name, "ofType") == 0)
			jsonb_put_null(state);
		else
			jsonb_put_null(state);
	}
	pushJsonbValue(state, WJB_END_OBJECT, NULL);
}

static bool
is_builtin_scalar_type_name(const char *type_name)
{
	return type_name != NULL &&
		(strcmp(type_name, "Boolean") == 0 ||
		 strcmp(type_name, "Int") == 0 ||
		 strcmp(type_name, "Float") == 0 ||
		 strcmp(type_name, "String") == 0 ||
		 strcmp(type_name, "ID") == 0 ||
		 strcmp(type_name, "BigInt") == 0);
}

static const char *
graphql_builtin_scalar_description(const char *type_name)
{
	if (type_name == NULL)
		return NULL;
	if (strcmp(type_name, "Boolean") == 0)
		return "The `Boolean` scalar type represents `true` or `false`.";
	if (strcmp(type_name, "Int") == 0)
		return "The `Int` scalar type represents a signed 32-bit numeric value.";
	if (strcmp(type_name, "Float") == 0)
		return "The `Float` scalar type represents a signed double-precision numeric value.";
	if (strcmp(type_name, "String") == 0)
		return "The `String` scalar type represents textual data.";
	if (strcmp(type_name, "ID") == 0)
		return "The `ID` scalar type represents a unique identifier.";
	if (strcmp(type_name, "BigInt") == 0)
		return "The `BigInt` scalar type represents a signed 64-bit integer value.";
	if (strcmp(type_name, "UUID") == 0)
		return "The `UUID` scalar type represents a universally unique identifier.";
	if (strcmp(type_name, "Date") == 0)
		return "The `Date` scalar type represents a calendar date.";
	if (strcmp(type_name, "Time") == 0)
		return "The `Time` scalar type represents a time of day.";
	if (strcmp(type_name, "DateTime") == 0)
		return "The `DateTime` scalar type represents a timestamp.";
	if (strcmp(type_name, "Bytes") == 0)
		return "The `Bytes` scalar type represents binary data.";
	if (strcmp(type_name, "Decimal") == 0)
		return "The `Decimal` scalar type represents an arbitrary-precision numeric value.";
	if (strcmp(type_name, "JSON") == 0)
		return "The `JSON` scalar type represents arbitrary JSON values.";
	return NULL;
}

static const char *
graphql_type_description(const GraphQLSchema *schema, const char *type_name)
{
	GraphQLTypeInfo *typeInfo;
	GraphQLInputObjectInfo *inputObject;
	GraphQLNamedTypeInfo *namedType;
	GraphQLTypeInfo *base_type = NULL;
	const char *builtin;

	if (type_name == NULL)
		return NULL;
	if ((builtin = graphql_builtin_scalar_description(type_name)) != NULL)
		return builtin;
	if (strcmp(type_name, "Query") == 0)
		return "The root query type of this schema.";
	if (strcmp(type_name, "Mutation") == 0)
		return "The root mutation type of this schema.";
	if (strcmp(type_name, "Subscription") == 0)
		return "The root subscription type of this schema.";
	if (strcmp(type_name, "__Schema") == 0)
		return "A GraphQL schema.";
	if (strcmp(type_name, "__Type") == 0)
		return "The fundamental unit of any GraphQL schema.";
	if (strcmp(type_name, "__Field") == 0)
		return "Object and interface types describe their fields with `__Field` values.";
	if (strcmp(type_name, "__InputValue") == 0)
		return "Arguments and input object fields are described by `__InputValue` values.";
	if (strcmp(type_name, "__EnumValue") == 0)
		return "Enum values are described by `__EnumValue` values.";
	if (strcmp(type_name, "__Directive") == 0)
		return "A directive supported by the GraphQL schema.";
	if (strcmp(type_name, "__TypeKind") == 0)
		return "An enum describing what kind of type a given `__Type` is.";
	if (strcmp(type_name, "__DirectiveLocation") == 0)
		return "An enum describing valid locations for directives.";

	if (is_synthetic_mutation_response_type(schema, type_name, &base_type))
		return "The response payload returned by a mutation field.";
	if (is_synthetic_aggregate_type(schema, type_name, &base_type))
		return "Aggregate result object for a relation.";

	typeInfo = find_type_by_graphql_name(schema, type_name);
	if (typeInfo != NULL)
		return typeInfo->description;

	inputObject = find_input_object_by_graphql_name(schema, type_name);
	if (inputObject != NULL)
		return inputObject->description;

	namedType = find_named_type_by_graphql_name(schema, type_name);
	if (namedType != NULL)
		return namedType->description;

	return NULL;
}

static const char *
graphql_directive_description(const char *directive_name)
{
	if (strcmp(directive_name, "include") == 0)
		return "Directs the executor to include this field or fragment only when the `if` argument is true.";
	if (strcmp(directive_name, "skip") == 0)
		return "Directs the executor to skip this field or fragment when the `if` argument is true.";
	if (strcmp(directive_name, "deprecated") == 0)
		return "Marks an element of a GraphQL schema as no longer supported.";
	if (strcmp(directive_name, "specifiedBy") == 0)
		return "Exposes the specification URL for a custom scalar.";
	if (strcmp(directive_name, "oneOf") == 0)
		return "Indicates that an input object accepts exactly one field.";
	return NULL;
}

static const char *
graphql_directive_arg_description(const char *directive_name,
								  const char *arg_name)
{
	if (strcmp(directive_name, "include") == 0 && strcmp(arg_name, "if") == 0)
		return "Included when true.";
	if (strcmp(directive_name, "skip") == 0 && strcmp(arg_name, "if") == 0)
		return "Skipped when true.";
	if (strcmp(directive_name, "deprecated") == 0 && strcmp(arg_name, "reason") == 0)
		return "Explains why this element is deprecated.";
	if (strcmp(directive_name, "specifiedBy") == 0 && strcmp(arg_name, "url") == 0)
		return "The URL that specifies the scalar behavior.";
	return NULL;
}

static const char *
graphql_root_field_description(const char *root_type_name, const char *field_name)
{
	static char buffer[256];

	if (strcmp(root_type_name, "Query") == 0)
	{
		if (strcmp(field_name, "__schema") == 0)
			return "Access the current GraphQL schema.";
		if (strcmp(field_name, "__type") == 0)
			return "Look up a type in the current GraphQL schema by name.";
		snprintf(buffer, sizeof(buffer), "Fetch rows from %s.", field_name);
		return buffer;
	}
	if (strcmp(root_type_name, "Mutation") == 0)
	{
		snprintf(buffer, sizeof(buffer), "Execute mutation field %s.", field_name);
		return buffer;
	}
	if (strcmp(root_type_name, "Subscription") == 0)
	{
		snprintf(buffer, sizeof(buffer), "Subscribe to changes for %s.", field_name);
		return buffer;
	}
	return NULL;
}

static const char *
graphql_mutation_arg_description(const char *field_name, const char *arg_name)
{
	static char buffer[256];

	snprintf(buffer, sizeof(buffer), "Argument %s for mutation %s.", arg_name, field_name);
	return buffer;
}

static const char *
graphql_query_arg_description(const char *field_name, const char *arg_name)
{
	static char buffer[256];

	snprintf(buffer, sizeof(buffer), "Argument %s for query field %s.", arg_name, field_name);
	return buffer;
}

static void
append_field_descriptor(JsonbInState *state,
						const GraphQLSchema *schema,
						List *selection_set,
						const char *field_name,
						const char *type_name,
						const char *description,
						bool not_null,
						MemoryContext mcxt)
{
	pushJsonbValue(state, WJB_BEGIN_OBJECT, NULL);
	foreach_node(GraphQLField, field, selection_set)
	{
		jsonb_put_key(state, field->alias ? field->alias : field->name);
		if (strcmp(field->name, "name") == 0)
			jsonb_put_string(state, field_name);
		else if (strcmp(field->name, "description") == 0)
			jsonb_put_string(state, description);
		else if (strcmp(field->name, "args") == 0)
		{
			pushJsonbValue(state, WJB_BEGIN_ARRAY, NULL);
			pushJsonbValue(state, WJB_END_ARRAY, NULL);
		}
		else if (strcmp(field->name, "type") == 0)
			append_jsonb_copy(state,
							  build_type_reference_json(schema, type_name, not_null,
														field->selection_set, mcxt));
		else if (strcmp(field->name, "isDeprecated") == 0)
			jsonb_put_bool(state, false);
		else
			jsonb_put_null(state);
	}
	pushJsonbValue(state, WJB_END_OBJECT, NULL);
}

static void
append_input_value_descriptor(JsonbInState *state,
							  const GraphQLSchema *schema,
							  List *selection_set,
							  const char *field_name,
							  const char *type_name,
							  const char *description,
							  bool not_null,
							  const char *default_value,
							  MemoryContext mcxt)
{
	pushJsonbValue(state, WJB_BEGIN_OBJECT, NULL);
	foreach_node(GraphQLField, field, selection_set)
	{
		jsonb_put_key(state, field->alias ? field->alias : field->name);
		if (strcmp(field->name, "name") == 0)
			jsonb_put_string(state, field_name);
		else if (strcmp(field->name, "description") == 0)
			jsonb_put_string(state, description);
		else if (strcmp(field->name, "deprecationReason") == 0)
			jsonb_put_null(state);
		else if (strcmp(field->name, "type") == 0)
			append_jsonb_copy(state,
							  build_type_reference_json(schema, type_name, not_null,
														field->selection_set, mcxt));
		else if (strcmp(field->name, "defaultValue") == 0)
		{
			if (default_value == NULL)
				jsonb_put_null(state);
			else
				jsonb_put_string(state, default_value);
		}
		else if (strcmp(field->name, "isDeprecated") == 0)
			jsonb_put_bool(state, false);
		else
			jsonb_put_null(state);
	}
	pushJsonbValue(state, WJB_END_OBJECT, NULL);
}

static void
append_meta_type_field_objects(JsonbInState *state,
							   const GraphQLSchema *schema,
							   const char *type_name,
							   List *selection_set,
							   MemoryContext mcxt)
{
	if (strcmp(type_name, "__Schema") == 0)
	{
		append_field_descriptor(state, schema, selection_set, "queryType", "__Type",
								"The root query type for this schema.", true, mcxt);
		append_field_descriptor(state, schema, selection_set, "mutationType", "__Type",
								"The root mutation type for this schema.", false, mcxt);
		append_field_descriptor(state, schema, selection_set, "subscriptionType", "__Type",
								"The root subscription type for this schema.", false, mcxt);
		append_field_descriptor(state, schema, selection_set, "types", "[__Type]",
								"All types referenced by this schema.", true, mcxt);
		append_field_descriptor(state, schema, selection_set, "directives", "[__Directive]",
								"All directives supported by this schema.", true, mcxt);
	}
	else if (strcmp(type_name, "__Type") == 0)
	{
		append_field_descriptor(state, schema, selection_set, "kind", "__TypeKind",
								"The kind of type this is.", true, mcxt);
		append_field_descriptor(state, schema, selection_set, "name", "String",
								"The name of this type.", false, mcxt);
		append_field_descriptor(state, schema, selection_set, "description", "String",
								"The description of this type.", false, mcxt);
		append_field_descriptor(state, schema, selection_set, "specifiedByURL", "String",
								"The URL that specifies the behavior of this scalar.", false, mcxt);
		append_field_descriptor(state, schema, selection_set, "fields", "[__Field]",
								"Fields defined by this object or interface type.", false, mcxt);
		append_field_descriptor(state, schema, selection_set, "inputFields", "[__InputValue]",
								"Input fields defined by this input object type.", false, mcxt);
		append_field_descriptor(state, schema, selection_set, "interfaces", "[__Type]",
								"Interfaces implemented by this type.", false, mcxt);
		append_field_descriptor(state, schema, selection_set, "enumValues", "[__EnumValue]",
								"Enum values defined by this enum type.", false, mcxt);
		append_field_descriptor(state, schema, selection_set, "possibleTypes", "[__Type]",
								"Possible concrete types for this abstract type.", false, mcxt);
		append_field_descriptor(state, schema, selection_set, "ofType", "__Type",
								"The wrapped type for list and non-null types.", false, mcxt);
	}
	else if (strcmp(type_name, "__Field") == 0)
	{
		append_field_descriptor(state, schema, selection_set, "name", "String",
								"The name of this field.", true, mcxt);
		append_field_descriptor(state, schema, selection_set, "description", "String",
								"The description of this field.", false, mcxt);
		append_field_descriptor(state, schema, selection_set, "args", "[__InputValue]",
								"Arguments accepted by this field.", true, mcxt);
		append_field_descriptor(state, schema, selection_set, "type", "__Type",
								"The return type of this field.", true, mcxt);
		append_field_descriptor(state, schema, selection_set, "isDeprecated", "Boolean",
								"Whether this field is deprecated.", true, mcxt);
		append_field_descriptor(state, schema, selection_set, "deprecationReason", "String",
								"The reason this field is deprecated.", false, mcxt);
	}
	else if (strcmp(type_name, "__InputValue") == 0)
	{
		append_field_descriptor(state, schema, selection_set, "name", "String",
								"The name of this input value.", true, mcxt);
		append_field_descriptor(state, schema, selection_set, "description", "String",
								"The description of this input value.", false, mcxt);
		append_field_descriptor(state, schema, selection_set, "type", "__Type",
								"The type of this input value.", true, mcxt);
		append_field_descriptor(state, schema, selection_set, "defaultValue", "String",
								"The default value used when this input value is omitted.", false, mcxt);
		append_field_descriptor(state, schema, selection_set, "isDeprecated", "Boolean",
								"Whether this input value is deprecated.", true, mcxt);
		append_field_descriptor(state, schema, selection_set, "deprecationReason", "String",
								"The reason this input value is deprecated.", false, mcxt);
	}
	else if (strcmp(type_name, "__EnumValue") == 0)
	{
		append_field_descriptor(state, schema, selection_set, "name", "String",
								"The name of this enum value.", true, mcxt);
		append_field_descriptor(state, schema, selection_set, "description", "String",
								"The description of this enum value.", false, mcxt);
		append_field_descriptor(state, schema, selection_set, "isDeprecated", "Boolean",
								"Whether this enum value is deprecated.", true, mcxt);
		append_field_descriptor(state, schema, selection_set, "deprecationReason", "String",
								"The reason this enum value is deprecated.", false, mcxt);
	}
	else if (strcmp(type_name, "__Directive") == 0)
	{
		append_field_descriptor(state, schema, selection_set, "name", "String",
								"The name of this directive.", true, mcxt);
		append_field_descriptor(state, schema, selection_set, "description", "String",
								"The description of this directive.", false, mcxt);
		append_field_descriptor(state, schema, selection_set, "isRepeatable", "Boolean",
								"Whether this directive can be repeated at a location.", true, mcxt);
		append_field_descriptor(state, schema, selection_set, "locations", "[__DirectiveLocation]",
								"Locations where this directive can be applied.", true, mcxt);
		append_field_descriptor(state, schema, selection_set, "args", "[__InputValue]",
								"Arguments accepted by this directive.", true, mcxt);
	}
}

static Jsonb *
build_introspection_schema_json(const GraphQLSchema *schema,
								List *selection_set,
								MemoryContext mcxt,
								char **error_message)
{
	JsonbInState state;
	memset(&state, 0, sizeof(state));
	state.outcontext = mcxt;
	pushJsonbValue(&state, WJB_BEGIN_OBJECT, NULL);
	foreach_node(GraphQLField, field, selection_set)
	{
		jsonb_put_key(&state, field->alias ? field->alias : field->name);
		if (strcmp(field->name, "queryType") == 0)
			append_jsonb_copy(&state,
							  build_query_type_json(schema, field->selection_set, mcxt));
		else if (strcmp(field->name, "mutationType") == 0)
			append_jsonb_copy(&state,
							  build_mutation_type_json(schema, field->selection_set, mcxt));
		else if (strcmp(field->name, "subscriptionType") == 0)
			append_jsonb_copy(&state,
							  build_subscription_type_json(schema, field->selection_set, mcxt));
		else if (strcmp(field->name, "types") == 0)
			append_jsonb_copy(&state,
							  build_schema_types_json(schema, field->selection_set,
													  mcxt, error_message));
		else if (strcmp(field->name, "directives") == 0)
			append_jsonb_copy(&state,
							  build_directives_json(field->selection_set, mcxt));
		else
			jsonb_put_null(&state);
	}
	pushJsonbValue(&state, WJB_END_OBJECT, NULL);
	return JsonbValueToJsonb(state.result);
}

static Jsonb *
build_introspection_named_type_json(const GraphQLSchema *schema,
									const char *type_name,
									List *selection_set,
									MemoryContext mcxt,
									char **error_message)
{
	JsonbInState state;
	const char *kind;

	(void) error_message;
	kind = introspection_named_type_kind(schema, type_name);
	if (kind == NULL)
		return NULL;

	memset(&state, 0, sizeof(state));
	state.outcontext = mcxt;
	pushJsonbValue(&state, WJB_BEGIN_OBJECT, NULL);
	foreach_node(GraphQLField, field, selection_set)
	{
		jsonb_put_key(&state, field->alias ? field->alias : field->name);
		if (strcmp(field->name, "kind") == 0)
			jsonb_put_string(&state, kind);
		else if (strcmp(field->name, "name") == 0)
			jsonb_put_string(&state, type_name);
		else if (strcmp(field->name, "description") == 0)
			jsonb_put_string(&state, graphql_type_description(schema, type_name));
		else if (strcmp(field->name, "fields") == 0)
		{
			if (strcmp(kind, "OBJECT") == 0)
				append_jsonb_copy(&state,
								  build_field_list_json(schema, type_name,
														field->selection_set,
														selected_field_has_true_argument(field, "includeDeprecated"),
														mcxt));
			else
				jsonb_put_null(&state);
		}
		else if (strcmp(field->name, "inputFields") == 0)
		{
			Jsonb *json = build_input_field_list_json(schema, type_name,
													 field->selection_set, mcxt);

			if (json == NULL)
				jsonb_put_null(&state);
			else
				append_jsonb_copy(&state, json);
		}
		else if (strcmp(field->name, "interfaces") == 0 ||
				 strcmp(field->name, "possibleTypes") == 0)
		{
			pushJsonbValue(&state, WJB_BEGIN_ARRAY, NULL);
			pushJsonbValue(&state, WJB_END_ARRAY, NULL);
		}
		else if (strcmp(field->name, "enumValues") == 0)
		{
			Jsonb *json = build_enum_value_list_json(schema, type_name,
													field->selection_set, mcxt);

			if (json == NULL)
				jsonb_put_null(&state);
			else
				append_jsonb_copy(&state, json);
		}
		else if (strcmp(field->name, "ofType") == 0)
			jsonb_put_null(&state);
		else
			jsonb_put_null(&state);
	}
	pushJsonbValue(&state, WJB_END_OBJECT, NULL);
	return JsonbValueToJsonb(state.result);
}

static Jsonb *
build_introspection_root_json(const GraphQLPlanNode *node,
							  const GraphQLSchema *schema,
							  MemoryContext mcxt,
							  char **error_message)
{
	if (node->kind == GRAPHQL_PLAN_INTROSPECTION_SCHEMA)
		return build_introspection_schema_json(schema, node->introspection_fields,
											   mcxt, error_message);
	if (node->kind == GRAPHQL_PLAN_INTROSPECTION_TYPE)
		return build_introspection_named_type_json(schema, node->type_name,
												   node->introspection_fields,
												   mcxt, error_message);
	return NULL;
}

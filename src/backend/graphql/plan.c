/*-------------------------------------------------------------------------
 *
 * plan.c
 *	  Compile parsed GraphQL documents into schema-resolved query plans.
 *
 * Portions Copyright (c) 2026, PostgreSQL Global Development Group
 *
 *-------------------------------------------------------------------------
 */

#include "postgres.h"

#include "graphql/plan.h"

#include "utils/builtins.h"

static GraphQLOperation *find_operation(const GraphQLDocument *document,
										const char *operation_name,
										char **error_message);
static GraphQLFragmentDefinition *find_fragment_definition(const GraphQLDocument *document,
														   const char *fragment_name);
static bool is_introspection_root_field(const char *field_name);
static const char *find_string_argument(List *arguments, const char *name);
static GraphQLValue *find_argument_value(List *arguments, const char *name);
static bool selection_should_include(const GraphQLField *field,
									 char **error_message);
static bool directive_if_value(const GraphQLDirective *directive,
							   bool *value,
							   char **error_message);
static bool type_condition_matches(const char *current_type_name,
								   const GraphQLField *field);
static List *expand_selection_fields(const GraphQLDocument *document,
									 const char *current_type_name,
									 List *fields,
									 MemoryContext mcxt,
									 char **error_message);
static GraphQLTypeInfo *find_root_type(const GraphQLSchema *schema,
									   const char *field_name);
static GraphQLTypeInfo *find_type_by_relid(const GraphQLSchema *schema, Oid relid);
static GraphQLColumnInfo *find_column(const GraphQLTypeInfo *typeInfo,
									  const char *field_name);
static GraphQLRelationshipInfo *find_relationship(const GraphQLTypeInfo *typeInfo,
												  const char *field_name);
static GraphQLPlanNode *compile_root_field(const GraphQLSchema *schema,
										   const GraphQLDocument *document,
										   Oid roleid,
										   const GraphQLField *field,
										   MemoryContext mcxt,
										   char **error_message);
static GraphQLPlanNode *compile_mutation_field(const GraphQLSchema *schema,
											   const GraphQLDocument *document,
											   Oid roleid,
											   const GraphQLField *field,
											   MemoryContext mcxt,
											   char **error_message);
static List *compile_child_fields(const GraphQLSchema *schema,
								  const GraphQLDocument *document,
								  Oid roleid,
								  const GraphQLTypeInfo *typeInfo,
								  List *fields,
								  MemoryContext mcxt,
								  char **error_message);
static bool root_field_is_aggregate(const char *field_name, const char **base_name);

GraphQLCompiledQuery *
GraphQLCompileDocument(const GraphQLSchema *schema,
					   Oid roleid,
					   const GraphQLDocument *document,
					   const char *operation_name,
					   MemoryContext mcxt,
					   char **error_message)
{
	GraphQLCompiledQuery *compiled;
	GraphQLOperation *operation;
	ListCell   *lc;

	Assert(schema != NULL);
	Assert(document != NULL);
	Assert(mcxt != NULL);

	operation = find_operation(document, operation_name, error_message);
	if (operation == NULL)
	{
		return NULL;
	}
	compiled = MemoryContextAllocZero(mcxt, sizeof(GraphQLCompiledQuery));
	compiled->mcxt = mcxt;
	compiled->operation_type = operation->type;
	compiled->operation_name = operation->name ? MemoryContextStrdup(mcxt, operation->name) : NULL;
	compiled->schema = schema;
	compiled->roots = NIL;

	foreach(lc, operation->selection_set)
	{
		List	   *expanded_roots;
		ListCell   *root_lc;
		GraphQLPlanNode *node;

		expanded_roots = expand_selection_fields(document,
												 operation->type == GRAPHQL_OP_MUTATION ? "Mutation" :
												 operation->type == GRAPHQL_OP_SUBSCRIPTION ? "Subscription" :
												 "Query",
												 list_make1(lfirst(lc)),
												 mcxt,
												 error_message);
		if (*error_message != NULL)
			return NULL;

		foreach(root_lc, expanded_roots)
		{
			GraphQLField *field = lfirst(root_lc);

			if (operation->type == GRAPHQL_OP_MUTATION)
				node = compile_mutation_field(schema, document, roleid, field, mcxt, error_message);
			else
				node = compile_root_field(schema, document, roleid, field, mcxt, error_message);
			if (node == NULL)
				return NULL;
			compiled->roots = lappend(compiled->roots, node);
		}
	}

	if (error_message != NULL)
		*error_message = NULL;
	return compiled;
}

static GraphQLFragmentDefinition *
find_fragment_definition(const GraphQLDocument *document, const char *fragment_name)
{
	ListCell   *lc;

	foreach(lc, document->fragment_definitions)
	{
		GraphQLFragmentDefinition *fragment = lfirst(lc);

		if (fragment->name != NULL && strcmp(fragment->name, fragment_name) == 0)
			return fragment;
	}
	return NULL;
}

static GraphQLOperation *
find_operation(const GraphQLDocument *document,
			   const char *operation_name,
			   char **error_message)
{
	ListCell   *lc;
	GraphQLOperation *first = NULL;

	if (document->operations == NIL)
	{
		if (error_message != NULL)
			*error_message = pstrdup("GraphQL plan error: document has no operations");
		return NULL;
	}

	first = linitial(document->operations);
	if (operation_name == NULL || *operation_name == '\0')
	{
		if (list_length(document->operations) > 1)
		{
			if (error_message != NULL)
				*error_message = pstrdup("GraphQL plan error: operationName is required when the document contains multiple operations");
			return NULL;
		}
		return first;
	}

	foreach(lc, document->operations)
	{
		GraphQLOperation *operation = lfirst(lc);

		if (operation->name != NULL && strcmp(operation->name, operation_name) == 0)
			return operation;
	}

	if (error_message != NULL)
		*error_message = psprintf("GraphQL plan error: operation \"%s\" was not found in the document",
								  operation_name);
	return NULL;
}

static bool
is_introspection_root_field(const char *field_name)
{
	return (strcmp(field_name, "__schema") == 0 ||
			strcmp(field_name, "__type") == 0);
}

static const char *
find_string_argument(List *arguments, const char *name)
{
	ListCell   *lc;

	foreach(lc, arguments)
	{
		GraphQLArgument *argument = lfirst(lc);

		if (strcmp(argument->name, name) != 0)
			continue;
		if (argument->value == NULL)
			return NULL;
		if (argument->value->kind == GRAPHQL_VALUE_STRING ||
			argument->value->kind == GRAPHQL_VALUE_ENUM)
			return argument->value->string_value;
		return NULL;
	}

	return NULL;
}

static GraphQLValue *
find_argument_value(List *arguments, const char *name)
{
	ListCell   *lc;

	foreach(lc, arguments)
	{
		GraphQLArgument *argument = lfirst(lc);

		if (strcmp(argument->name, name) == 0)
			return argument->value;
	}

	return NULL;
}

static bool
directive_if_value(const GraphQLDirective *directive,
				   bool *value,
				   char **error_message)
{
	GraphQLValue *if_value;

	if_value = find_argument_value(directive->arguments, "if");
	if (if_value == NULL)
	{
		if (error_message != NULL)
			*error_message = psprintf("GraphQL plan error: directive @%s requires an if argument",
									  directive->name);
		return false;
	}
	if (if_value->kind != GRAPHQL_VALUE_BOOL)
	{
		if (error_message != NULL)
			*error_message = psprintf("GraphQL plan error: directive @%s currently requires a literal boolean if argument",
									  directive->name);
		return false;
	}
	*value = if_value->bool_value;
	return true;
}

static bool
selection_should_include(const GraphQLField *field, char **error_message)
{
	ListCell   *lc;
	bool		include = true;

	foreach(lc, field->directives)
	{
		GraphQLDirective *directive = lfirst(lc);
		bool		if_value = false;

		if (strcmp(directive->name, "skip") == 0)
		{
			if (!directive_if_value(directive, &if_value, error_message))
				return false;
			if (if_value)
				include = false;
		}
		else if (strcmp(directive->name, "include") == 0)
		{
			if (!directive_if_value(directive, &if_value, error_message))
				return false;
			if (!if_value)
				include = false;
		}
		else
		{
			if (error_message != NULL)
				*error_message = psprintf("GraphQL plan error: unsupported directive @%s",
										  directive->name);
			return false;
		}
	}

	return include;
}

static bool
type_condition_matches(const char *current_type_name, const GraphQLField *field)
{
	if (field->type_condition == NULL || current_type_name == NULL)
		return true;
	return strcmp(field->type_condition, current_type_name) == 0;
}

static List *
expand_selection_fields(const GraphQLDocument *document,
						 const char *current_type_name,
						 List *fields,
						 MemoryContext mcxt,
						 char **error_message)
{
	List	   *expanded = NIL;
	ListCell   *lc;

	foreach(lc, fields)
	{
		GraphQLField *field = lfirst(lc);

		if (!selection_should_include(field, error_message))
		{
			if (error_message != NULL && *error_message != NULL)
				return NIL;
			continue;
		}
		if (*error_message != NULL)
			return NIL;
		if (!field->is_fragment_spread && !field->is_inline_fragment)
		{
			expanded = lappend(expanded, field);
			continue;
		}

		if (field->is_fragment_spread)
		{
			GraphQLFragmentDefinition *fragment;
			List	   *fragment_fields;

			fragment = find_fragment_definition(document, field->name);
			if (fragment == NULL)
			{
				if (error_message != NULL)
					*error_message = psprintf("GraphQL plan error: fragment \"%s\" was not found",
											  field->name);
				return NIL;
			}
			if (fragment->type_condition != NULL &&
				current_type_name != NULL &&
				strcmp(fragment->type_condition, current_type_name) != 0)
				continue;

			fragment_fields = expand_selection_fields(document,
													  fragment->type_condition ? fragment->type_condition : current_type_name,
													  fragment->selection_set,
													  mcxt,
													  error_message);
			if (*error_message != NULL)
				return NIL;
			expanded = list_concat(expanded, fragment_fields);
			continue;
		}

		if (!type_condition_matches(current_type_name, field))
			continue;

		if (field->selection_set != NIL)
		{
			List *inline_fields = expand_selection_fields(document,
														  field->type_condition ? field->type_condition : current_type_name,
														  field->selection_set,
														  mcxt,
														  error_message);
			if (*error_message != NULL)
				return NIL;
			expanded = list_concat(expanded, inline_fields);
		}
	}

	return expanded;
}

static GraphQLTypeInfo *
find_root_type(const GraphQLSchema *schema, const char *field_name)
{
	ListCell   *lc;

	foreach(lc, schema->types)
	{
		GraphQLTypeInfo *typeInfo = lfirst(lc);

		if (strcmp(typeInfo->graphql_name, field_name) == 0 ||
			strcmp(typeInfo->relation_name, field_name) == 0)
			return typeInfo;
	}

	return NULL;
}

static bool
root_field_is_aggregate(const char *field_name, const char **base_name)
{
	static const char *suffix = "_aggregate";
	Size		field_len;
	Size		suffix_len = strlen(suffix);

	field_len = strlen(field_name);
	if (field_len <= suffix_len)
		return false;
	if (strcmp(field_name + field_len - suffix_len, suffix) != 0)
		return false;

	if (base_name != NULL)
		*base_name = pnstrdup(field_name, field_len - suffix_len);
	return true;
}

static GraphQLTypeInfo *
find_type_by_relid(const GraphQLSchema *schema, Oid relid)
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

static GraphQLColumnInfo *
find_column(const GraphQLTypeInfo *typeInfo, const char *field_name)
{
	ListCell   *lc;

	foreach(lc, typeInfo->columns)
	{
		GraphQLColumnInfo *column = lfirst(lc);

		if (strcmp(column->graphql_name, field_name) == 0 ||
			strcmp(column->column_name, field_name) == 0)
			return column;
	}

	return NULL;
}

static GraphQLRelationshipInfo *
find_relationship(const GraphQLTypeInfo *typeInfo, const char *field_name)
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

static GraphQLPlanNode *
compile_root_field(const GraphQLSchema *schema,
				   const GraphQLDocument *document,
				   Oid roleid,
				   const GraphQLField *field,
				   MemoryContext mcxt,
				   char **error_message)
{
	GraphQLTypeInfo *typeInfo;
	GraphQLPlanNode *node;
	const char *aggregate_base_name = NULL;
	bool		is_aggregate = false;

	if (is_introspection_root_field(field->name))
	{
		if (field->selection_set == NIL)
		{
			if (error_message != NULL)
				*error_message = psprintf("GraphQL plan error: root field \"%s\" requires a selection set",
										  field->name);
			return NULL;
		}

		node = MemoryContextAllocZero(mcxt, sizeof(GraphQLPlanNode));
		node->kind = (strcmp(field->name, "__schema") == 0) ?
			GRAPHQL_PLAN_INTROSPECTION_SCHEMA :
			GRAPHQL_PLAN_INTROSPECTION_TYPE;
		node->field_name = MemoryContextStrdup(mcxt, field->name);
		node->response_name = MemoryContextStrdup(mcxt,
												  field->alias ? field->alias : field->name);
		node->arguments = field->arguments;
		node->introspection_fields = field->selection_set;

		if (node->kind == GRAPHQL_PLAN_INTROSPECTION_TYPE)
		{
			const char *type_name = find_string_argument(field->arguments, "name");

			if (type_name == NULL || *type_name == '\0')
			{
				if (error_message != NULL)
					*error_message = pstrdup("GraphQL plan error: __type requires a string name argument");
				return NULL;
			}
			node->type_name = MemoryContextStrdup(mcxt, type_name);
		}

		return node;
	}

	is_aggregate = root_field_is_aggregate(field->name, &aggregate_base_name);
	typeInfo = find_root_type(schema, is_aggregate ? aggregate_base_name : field->name);
	if (typeInfo == NULL)
	{
		if (error_message != NULL)
			*error_message = psprintf("GraphQL plan error: root field \"%s\" does not map to a relation",
									  field->name);
		return NULL;
	}
	if (field->selection_set == NIL)
	{
		if (error_message != NULL)
			*error_message = psprintf("GraphQL plan error: root field \"%s\" requires a selection set",
									  field->name);
		return NULL;
	}

	node = MemoryContextAllocZero(mcxt, sizeof(GraphQLPlanNode));
	node->kind = is_aggregate ? GRAPHQL_PLAN_AGGREGATE : GRAPHQL_PLAN_ROOT;
	node->field_name = MemoryContextStrdup(mcxt, field->name);
	node->response_name = MemoryContextStrdup(mcxt,
											  field->alias ? field->alias : field->name);
	node->relid = typeInfo->relid;
	node->arguments = field->arguments;
	node->mutation_where = find_argument_value(field->arguments, "where");
	node->query_order_by = find_argument_value(field->arguments, "order_by");
	node->query_limit = find_argument_value(field->arguments, "limit");
	node->query_offset = find_argument_value(field->arguments, "offset");
	if (is_aggregate)
		node->introspection_fields = field->selection_set;
	else
	{
		List *expanded_children = expand_selection_fields(document,
														  typeInfo->graphql_name,
														  field->selection_set,
														  mcxt,
														  error_message);
		if (*error_message != NULL)
			return NULL;
		node->children = compile_child_fields(schema, document, roleid, typeInfo,
											  expanded_children, mcxt,
											  error_message);
	}
	if (node->children == NIL && field->selection_set != NIL && error_message != NULL &&
		*error_message != NULL && !is_aggregate)
		return NULL;
	if (is_aggregate)
	{
		ListCell *lc;
		bool		has_count = false;

		foreach(lc, field->selection_set)
		{
			GraphQLField *selected = lfirst(lc);

			if (strcmp(selected->name, "count") == 0)
			{
				if (selected->selection_set != NIL)
				{
					if (error_message != NULL)
						*error_message = pstrdup("GraphQL plan error: aggregate count cannot have a selection set");
					return NULL;
				}
				has_count = true;
				continue;
			}
			if (error_message != NULL)
				*error_message = psprintf("GraphQL plan error: unsupported aggregate field selection \"%s\"",
										  selected->name);
			return NULL;
		}
		if (!has_count)
		{
			if (error_message != NULL)
				*error_message = pstrdup("GraphQL plan error: aggregate selection set must request count");
			return NULL;
		}
	}
	if (GraphQLPolicyHasRowFilter(typeInfo->relid, roleid))
		node->row_filter = MemoryContextStrdup(mcxt,
											   GraphQLPolicyGetRowFilter(typeInfo->relid, roleid));
	return node;
}

static GraphQLPlanNode *
compile_mutation_field(const GraphQLSchema *schema,
					   const GraphQLDocument *document,
					   Oid roleid,
					   const GraphQLField *field,
					   MemoryContext mcxt,
					   char **error_message)
{
	GraphQLTypeInfo *typeInfo;
	GraphQLPlanNode *node;
	char	   *prefix_end;
	ListCell   *lc;
	bool		has_returning = false;

	if (field->selection_set == NIL)
	{
		if (error_message != NULL)
			*error_message = psprintf("GraphQL plan error: mutation field \"%s\" requires a selection set",
									  field->name);
		return NULL;
	}

	node = MemoryContextAllocZero(mcxt, sizeof(GraphQLPlanNode));
	node->field_name = MemoryContextStrdup(mcxt, field->name);
	node->response_name = MemoryContextStrdup(mcxt,
											  field->alias ? field->alias : field->name);

	if (strncmp(field->name, "insert_", 7) == 0)
	{
		node->kind = GRAPHQL_PLAN_MUTATION_INSERT;
		prefix_end = field->name + 7;
		node->mutation_objects = find_argument_value(field->arguments, "objects");
		if (node->mutation_objects == NULL)
		{
			if (error_message != NULL)
				*error_message = psprintf("GraphQL plan error: mutation \"%s\" requires an objects argument",
										  field->name);
			return NULL;
		}
	}
	else if (strncmp(field->name, "update_", 7) == 0)
	{
		node->kind = GRAPHQL_PLAN_MUTATION_UPDATE;
		prefix_end = field->name + 7;
		node->mutation_where = find_argument_value(field->arguments, "where");
		node->mutation_set = find_argument_value(field->arguments, "set");
		if (node->mutation_where == NULL || node->mutation_set == NULL)
		{
			if (error_message != NULL)
				*error_message = psprintf("GraphQL plan error: mutation \"%s\" requires where and set arguments",
										  field->name);
			return NULL;
		}
	}
	else if (strncmp(field->name, "delete_", 7) == 0)
	{
		node->kind = GRAPHQL_PLAN_MUTATION_DELETE;
		prefix_end = field->name + 7;
		node->mutation_where = find_argument_value(field->arguments, "where");
		if (node->mutation_where == NULL)
		{
			if (error_message != NULL)
				*error_message = psprintf("GraphQL plan error: mutation \"%s\" requires a where argument",
										  field->name);
			return NULL;
		}
	}
	else
	{
		if (error_message != NULL)
			*error_message = psprintf("GraphQL plan error: unsupported mutation field \"%s\"",
									  field->name);
		return NULL;
	}

	typeInfo = find_root_type(schema, prefix_end);
	if (typeInfo == NULL)
	{
		if (error_message != NULL)
			*error_message = psprintf("GraphQL plan error: mutation field \"%s\" does not map to a relation",
									  field->name);
		return NULL;
	}

	node->relid = typeInfo->relid;
	node->arguments = field->arguments;
	if (GraphQLPolicyHasRowFilter(typeInfo->relid, roleid))
		node->row_filter = MemoryContextStrdup(mcxt,
											   GraphQLPolicyGetRowFilter(typeInfo->relid, roleid));

	foreach(lc, field->selection_set)
	{
		GraphQLField *selected = lfirst(lc);

		if (strcmp(selected->name, "affected_rows") == 0)
		{
			if (selected->selection_set != NIL)
			{
				if (error_message != NULL)
					*error_message = pstrdup("GraphQL plan error: affected_rows cannot have a selection set");
				return NULL;
			}
			node->mutation_return_affected_rows = true;
			continue;
		}

		if (strcmp(selected->name, "returning") == 0)
		{
			if (selected->selection_set == NIL)
			{
				if (error_message != NULL)
					*error_message = pstrdup("GraphQL plan error: returning requires a selection set");
				return NULL;
			}
			node->children = compile_child_fields(schema, document, roleid, typeInfo,
												  expand_selection_fields(document,
																		  typeInfo->graphql_name,
																		  selected->selection_set,
																		  mcxt,
																		  error_message),
												  mcxt,
												  error_message);
			if (node->children == NIL && error_message != NULL && *error_message != NULL)
				return NULL;
			has_returning = true;
			continue;
		}

		if (error_message != NULL)
			*error_message = psprintf("GraphQL plan error: mutation field selection \"%s\" is unsupported",
									  selected->name);
		return NULL;
	}

	if (!node->mutation_return_affected_rows && !has_returning)
	{
		if (error_message != NULL)
			*error_message = pstrdup("GraphQL plan error: mutation selection set must request affected_rows and/or returning");
		return NULL;
	}

	return node;
}

static List *
compile_child_fields(const GraphQLSchema *schema,
					 const GraphQLDocument *document,
					 Oid roleid,
					 const GraphQLTypeInfo *typeInfo,
					 List *fields,
					 MemoryContext mcxt,
					 char **error_message)
{
	List	   *children = NIL;
	ListCell   *lc;

	foreach(lc, fields)
	{
		GraphQLField *field = lfirst(lc);
		GraphQLColumnInfo *column;
		GraphQLRelationshipInfo *relationship;
		GraphQLPlanNode *node;

		column = find_column(typeInfo, field->name);
		if (column != NULL)
		{
			if (field->selection_set != NIL)
			{
				if (error_message != NULL)
					*error_message = psprintf("GraphQL plan error: scalar field \"%s\" cannot have a selection set",
											  field->name);
				return NIL;
			}
			node = MemoryContextAllocZero(mcxt, sizeof(GraphQLPlanNode));
			node->kind = GRAPHQL_PLAN_COLUMN;
			node->field_name = MemoryContextStrdup(mcxt, field->name);
			node->response_name = MemoryContextStrdup(mcxt,
													  field->alias ? field->alias : field->name);
			node->relid = typeInfo->relid;
			node->attnum = column->attnum;
			children = lappend(children, node);
			continue;
		}

		relationship = find_relationship(typeInfo, field->name);
		if (relationship != NULL)
		{
			GraphQLTypeInfo *targetType = find_type_by_relid(schema, relationship->target_relid);

			if (targetType == NULL)
			{
				if (error_message != NULL)
					*error_message = psprintf("GraphQL plan error: relationship target for \"%s\" is missing",
											  field->name);
				return NIL;
			}
			if (field->selection_set == NIL)
			{
				if (error_message != NULL)
					*error_message = psprintf("GraphQL plan error: relationship field \"%s\" requires a selection set",
											  field->name);
				return NIL;
			}

			node = MemoryContextAllocZero(mcxt, sizeof(GraphQLPlanNode));
			node->kind = GRAPHQL_PLAN_RELATIONSHIP;
			node->field_name = MemoryContextStrdup(mcxt, field->name);
			node->response_name = MemoryContextStrdup(mcxt,
													  field->alias ? field->alias : field->name);
			node->relid = relationship->target_relid;
			node->is_array = relationship->is_array;
			node->nkeys = relationship->nkeys;
			memcpy(node->source_keys, relationship->source_keys,
				   sizeof(AttrNumber) * relationship->nkeys);
			memcpy(node->target_keys, relationship->target_keys,
				   sizeof(AttrNumber) * relationship->nkeys);
			node->arguments = field->arguments;
			node->mutation_where = find_argument_value(field->arguments, "where");
			node->query_order_by = find_argument_value(field->arguments, "order_by");
			node->query_limit = find_argument_value(field->arguments, "limit");
			node->query_offset = find_argument_value(field->arguments, "offset");
			if (GraphQLPolicyHasRowFilter(relationship->target_relid, roleid))
				node->row_filter = MemoryContextStrdup(mcxt,
													   GraphQLPolicyGetRowFilter(relationship->target_relid,
																			 roleid));
			node->children = compile_child_fields(schema, document, roleid, targetType,
												  expand_selection_fields(document,
																		  targetType->graphql_name,
																		  field->selection_set,
																		  mcxt,
																		  error_message),
												  mcxt,
												  error_message);
			if (node->children == NIL && field->selection_set != NIL &&
				error_message != NULL && *error_message != NULL)
				return NIL;
			children = lappend(children, node);
			continue;
		}

		if (error_message != NULL)
			*error_message = psprintf("GraphQL plan error: field \"%s\" does not exist on \"%s\"",
									  field->name, typeInfo->graphql_name);
		return NIL;
	}

	return children;
}

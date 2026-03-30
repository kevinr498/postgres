/*-------------------------------------------------------------------------
 *
 * parser.h
 *	  GraphQL parser types and entry points.
 *
 * Portions Copyright (c) 2026, PostgreSQL Global Development Group
 *
 *-------------------------------------------------------------------------
 */
#ifndef GRAPHQL_PARSER_H
#define GRAPHQL_PARSER_H

#include "postgres.h"

#include "nodes/pg_list.h"
#include "utils/memutils.h"

typedef enum GraphQLOperationType
{
	GRAPHQL_OP_QUERY,
	GRAPHQL_OP_MUTATION,
	GRAPHQL_OP_SUBSCRIPTION
} GraphQLOperationType;

typedef enum GraphQLValueKind
{
	GRAPHQL_VALUE_NULL,
	GRAPHQL_VALUE_INT,
	GRAPHQL_VALUE_FLOAT,
	GRAPHQL_VALUE_STRING,
	GRAPHQL_VALUE_BOOL,
	GRAPHQL_VALUE_ENUM,
	GRAPHQL_VALUE_LIST,
	GRAPHQL_VALUE_OBJECT,
	GRAPHQL_VALUE_VARIABLE
} GraphQLValueKind;

typedef struct GraphQLValue GraphQLValue;
typedef struct GraphQLTypeRef GraphQLTypeRef;

typedef struct GraphQLArgument
{
	char	   *name;
	GraphQLValue *value;
} GraphQLArgument;

typedef struct GraphQLDirective
{
	char	   *name;
	List	   *arguments;		/* GraphQLArgument */
} GraphQLDirective;

typedef struct GraphQLObjectField
{
	char	   *name;
	GraphQLValue *value;
} GraphQLObjectField;

struct GraphQLValue
{
	GraphQLValueKind kind;
	bool		is_defaulted;
	char	   *string_value;
	int64		int_value;
	double		float_value;
	bool		bool_value;
	List	   *items;			/* GraphQLValue or GraphQLObjectField */
};

struct GraphQLTypeRef
{
	char	   *name;
	bool		is_list;
	bool		non_null;
	bool		element_non_null;
};

typedef struct GraphQLVariableDefinition
{
	char	   *name;
	GraphQLTypeRef *type;
	GraphQLValue *default_value;
} GraphQLVariableDefinition;

typedef struct GraphQLField
{
	char	   *name;
	char	   *alias;
	List	   *arguments;		/* GraphQLArgument */
	List	   *directives;		/* GraphQLDirective */
	List	   *selection_set;	/* GraphQLField */
	char	   *type_condition;
	bool		is_fragment_spread;
	bool		is_inline_fragment;
	int			location;
} GraphQLField;

typedef struct GraphQLFragmentDefinition
{
	char	   *name;
	char	   *type_condition;
	List	   *directives;		/* GraphQLDirective */
	List	   *selection_set;	/* GraphQLField */
} GraphQLFragmentDefinition;

typedef struct GraphQLOperation
{
	GraphQLOperationType type;
	char	   *name;
	List	   *variable_definitions;	/* GraphQLVariableDefinition */
	List	   *selection_set;	/* GraphQLField */
} GraphQLOperation;

typedef struct GraphQLDocument
{
	MemoryContext mcxt;
	List	   *operations;		/* GraphQLOperation */
	List	   *fragment_definitions;	/* GraphQLFragmentDefinition */
} GraphQLDocument;

extern GraphQLDocument *GraphQLParseDocument(const char *query,
											 MemoryContext mcxt,
											 char **error_message);

#endif							/* GRAPHQL_PARSER_H */

/*-------------------------------------------------------------------------
 *
 * parser.c
 *	  Recursive-descent parser for a useful GraphQL subset.
 *
 * Portions Copyright (c) 2026, PostgreSQL Global Development Group
 *
 *-------------------------------------------------------------------------
 */

#include "postgres.h"

#include <ctype.h>

#include "graphql/parser.h"

#include "utils/builtins.h"

typedef struct GraphQLParserState
{
	const char *input;
	int			length;
	int			pos;
	MemoryContext mcxt;
	char	   *error_message;
} GraphQLParserState;

static void skip_ignored(GraphQLParserState *state);
static bool consume_char(GraphQLParserState *state, char ch);
static bool peek_char(GraphQLParserState *state, char ch);
static bool at_eof(GraphQLParserState *state);
static char *parse_name(GraphQLParserState *state);
static GraphQLOperation *parse_operation(GraphQLParserState *state);
static GraphQLFragmentDefinition *parse_fragment_definition(GraphQLParserState *state);
static List *parse_variable_definitions(GraphQLParserState *state);
static GraphQLVariableDefinition *parse_variable_definition(GraphQLParserState *state);
static GraphQLTypeRef *parse_type_ref(GraphQLParserState *state);
static List *parse_selection_set(GraphQLParserState *state);
static GraphQLField *parse_field(GraphQLParserState *state);
static GraphQLField *parse_fragment_selection(GraphQLParserState *state);
static List *parse_arguments(GraphQLParserState *state);
static GraphQLArgument *parse_argument(GraphQLParserState *state);
static List *parse_directives(GraphQLParserState *state);
static GraphQLDirective *parse_directive(GraphQLParserState *state);
static GraphQLValue *parse_value(GraphQLParserState *state);
static GraphQLValue *parse_number_value(GraphQLParserState *state);
static GraphQLValue *parse_string_value(GraphQLParserState *state);
static GraphQLValue *parse_list_value(GraphQLParserState *state);
static GraphQLValue *parse_object_value(GraphQLParserState *state);
static GraphQLObjectField *parse_object_field(GraphQLParserState *state);
static void parser_error(GraphQLParserState *state, const char *fmt,...) pg_attribute_printf(2, 3);
static void *gql_palloc0(GraphQLParserState *state, Size size);
static char *gql_pstrdup(GraphQLParserState *state, const char *value);

GraphQLDocument *
GraphQLParseDocument(const char *query, MemoryContext mcxt, char **error_message)
{
	GraphQLParserState state;
	GraphQLDocument *document;

	Assert(query != NULL);
	Assert(mcxt != NULL);

	memset(&state, 0, sizeof(state));
	state.input = query;
	state.length = strlen(query);
	state.pos = 0;
	state.mcxt = mcxt;

	document = MemoryContextAllocZero(mcxt, sizeof(GraphQLDocument));
	document->mcxt = mcxt;
	document->operations = NIL;
	document->fragment_definitions = NIL;

	skip_ignored(&state);
	while (!at_eof(&state) && state.error_message == NULL)
	{
		int save_pos = state.pos;
		char *name = parse_name(&state);

		state.pos = save_pos;
		if (name != NULL && strcmp(name, "fragment") == 0)
			document->fragment_definitions = lappend(document->fragment_definitions,
													 parse_fragment_definition(&state));
		else
			document->operations = lappend(document->operations, parse_operation(&state));
	}

	if (state.error_message == NULL && document->operations == NIL)
		parser_error(&state, "empty GraphQL document");

	if (state.error_message != NULL)
	{
		if (error_message != NULL)
			*error_message = pstrdup(state.error_message);
		return NULL;
	}

	if (error_message != NULL)
		*error_message = NULL;
	return document;
}

static void
skip_ignored(GraphQLParserState *state)
{
	while (state->pos < state->length)
	{
		char ch = state->input[state->pos];

		if (isspace((unsigned char) ch) || ch == ',')
		{
			state->pos++;
			continue;
		}
		if (ch == '#')
		{
			while (state->pos < state->length &&
				   state->input[state->pos] != '\n')
				state->pos++;
			continue;
		}
		break;
	}
}

static bool
consume_char(GraphQLParserState *state, char ch)
{
	skip_ignored(state);
	if (state->pos < state->length && state->input[state->pos] == ch)
	{
		state->pos++;
		return true;
	}
	return false;
}

static bool
peek_char(GraphQLParserState *state, char ch)
{
	skip_ignored(state);
	return state->pos < state->length && state->input[state->pos] == ch;
}

static bool
at_eof(GraphQLParserState *state)
{
	skip_ignored(state);
	return state->pos >= state->length;
}

static char *
parse_name(GraphQLParserState *state)
{
	int			start;
	int			len;
	char	   *result;

	skip_ignored(state);
	if (state->pos >= state->length)
	{
		parser_error(state, "unexpected end of input while parsing name");
		return NULL;
	}

	start = state->pos;
	if (!(isalpha((unsigned char) state->input[state->pos]) ||
		  state->input[state->pos] == '_'))
	{
		parser_error(state, "expected name at position %d", state->pos);
		return NULL;
	}
	state->pos++;

	while (state->pos < state->length)
	{
		char ch = state->input[state->pos];

		if (!(isalnum((unsigned char) ch) || ch == '_'))
			break;
		state->pos++;
	}

	len = state->pos - start;
	result = MemoryContextAlloc(state->mcxt, len + 1);
	memcpy(result, state->input + start, len);
	result[len] = '\0';
	return result;
}

static GraphQLOperation *
parse_operation(GraphQLParserState *state)
{
	GraphQLOperation *op;
	char	   *name;

	skip_ignored(state);
	op = gql_palloc0(state, sizeof(GraphQLOperation));

	if (peek_char(state, '{'))
	{
		op->type = GRAPHQL_OP_QUERY;
		op->selection_set = parse_selection_set(state);
		return op;
	}

	name = parse_name(state);
	if (name == NULL)
		return op;

	if (strcmp(name, "query") == 0)
		op->type = GRAPHQL_OP_QUERY;
	else if (strcmp(name, "mutation") == 0)
		op->type = GRAPHQL_OP_MUTATION;
	else if (strcmp(name, "subscription") == 0)
		op->type = GRAPHQL_OP_SUBSCRIPTION;
	else
	{
		parser_error(state, "unsupported operation type \"%s\"", name);
		return op;
	}

	if (!peek_char(state, '{'))
		op->name = parse_name(state);
	if (peek_char(state, '('))
		op->variable_definitions = parse_variable_definitions(state);
	op->selection_set = parse_selection_set(state);
	return op;
}

static GraphQLFragmentDefinition *
parse_fragment_definition(GraphQLParserState *state)
{
	GraphQLFragmentDefinition *fragment;
	char	   *keyword;

	fragment = gql_palloc0(state, sizeof(GraphQLFragmentDefinition));
	keyword = parse_name(state);
	if (keyword == NULL)
		return fragment;
	if (strcmp(keyword, "fragment") != 0)
	{
		parser_error(state, "expected fragment definition at position %d", state->pos);
		return fragment;
	}

	fragment->name = parse_name(state);
	keyword = parse_name(state);
	if (keyword == NULL || strcmp(keyword, "on") != 0)
	{
		parser_error(state, "expected \"on\" in fragment definition at position %d", state->pos);
		return fragment;
	}
	fragment->type_condition = parse_name(state);
	if (peek_char(state, '@'))
		fragment->directives = parse_directives(state);
	fragment->selection_set = parse_selection_set(state);
	return fragment;
}

static List *
parse_variable_definitions(GraphQLParserState *state)
{
	List	   *definitions = NIL;

	if (!consume_char(state, '('))
	{
		parser_error(state, "expected '(' at position %d", state->pos);
		return NIL;
	}

	while (!at_eof(state) && state->error_message == NULL)
	{
		skip_ignored(state);
		if (peek_char(state, ')'))
			break;
		definitions = lappend(definitions, parse_variable_definition(state));
	}

	if (!consume_char(state, ')'))
		parser_error(state, "expected ')' at position %d", state->pos);

	return definitions;
}

static GraphQLVariableDefinition *
parse_variable_definition(GraphQLParserState *state)
{
	GraphQLVariableDefinition *definition;
	GraphQLValue *default_value = NULL;

	definition = gql_palloc0(state, sizeof(GraphQLVariableDefinition));
	if (!consume_char(state, '$'))
	{
		parser_error(state, "expected '$' at position %d", state->pos);
		return definition;
	}

	definition->name = parse_name(state);
	if (!consume_char(state, ':'))
	{
		parser_error(state, "expected ':' after variable name at position %d", state->pos);
		return definition;
	}

	definition->type = parse_type_ref(state);
	if (consume_char(state, '='))
		default_value = parse_value(state);
	definition->default_value = default_value;
	if (default_value != NULL)
		default_value->is_defaulted = true;
	return definition;
}

static GraphQLTypeRef *
parse_type_ref(GraphQLParserState *state)
{
	GraphQLTypeRef *type = gql_palloc0(state, sizeof(GraphQLTypeRef));

	if (consume_char(state, '['))
	{
		type->is_list = true;
		type->name = parse_name(state);
		if (consume_char(state, '!'))
			type->element_non_null = true;
		if (!consume_char(state, ']'))
		{
			parser_error(state, "expected ']' at position %d", state->pos);
			return type;
		}
	}
	else
		type->name = parse_name(state);

	if (consume_char(state, '!'))
		type->non_null = true;

	return type;
}

static List *
parse_selection_set(GraphQLParserState *state)
{
	List	   *fields = NIL;

	if (!consume_char(state, '{'))
	{
		parser_error(state, "expected '{' at position %d", state->pos);
		return NIL;
	}

	while (!at_eof(state) && state->error_message == NULL)
	{
		skip_ignored(state);
		if (peek_char(state, '}'))
			break;
		if (state->pos + 2 < state->length &&
			state->input[state->pos] == '.' &&
			state->input[state->pos + 1] == '.' &&
			state->input[state->pos + 2] == '.')
			fields = lappend(fields, parse_fragment_selection(state));
		else
			fields = lappend(fields, parse_field(state));
	}

	if (!consume_char(state, '}'))
		parser_error(state, "expected '}' at position %d", state->pos);

	return fields;
}

static GraphQLField *
parse_field(GraphQLParserState *state)
{
	GraphQLField *field;
	char	   *first_name;

	field = gql_palloc0(state, sizeof(GraphQLField));
	field->location = state->pos;

	first_name = parse_name(state);
	if (first_name == NULL)
		return field;

	if (consume_char(state, ':'))
	{
		field->alias = first_name;
		field->name = parse_name(state);
	}
	else
		field->name = first_name;

	if (peek_char(state, '('))
		field->arguments = parse_arguments(state);
	if (peek_char(state, '@'))
		field->directives = parse_directives(state);

	if (peek_char(state, '{'))
		field->selection_set = parse_selection_set(state);

	return field;
}

static GraphQLField *
parse_fragment_selection(GraphQLParserState *state)
{
	GraphQLField *field;
	char	   *name;

	field = gql_palloc0(state, sizeof(GraphQLField));
	field->location = state->pos;

	if (!(state->pos + 2 < state->length &&
		  state->input[state->pos] == '.' &&
		  state->input[state->pos + 1] == '.' &&
		  state->input[state->pos + 2] == '.'))
	{
		parser_error(state, "expected fragment spread at position %d", state->pos);
		return field;
	}
	state->pos += 3;
	skip_ignored(state);

	name = parse_name(state);
	if (name != NULL && strcmp(name, "on") == 0)
	{
		field->is_inline_fragment = true;
		field->type_condition = parse_name(state);
	}
	else
	{
		field->is_fragment_spread = true;
		field->name = name;
	}

	if (peek_char(state, '@'))
		field->directives = parse_directives(state);
	if (field->is_inline_fragment)
		field->selection_set = parse_selection_set(state);
	return field;
}

static List *
parse_arguments(GraphQLParserState *state)
{
	List	   *args = NIL;

	if (!consume_char(state, '('))
	{
		parser_error(state, "expected '(' at position %d", state->pos);
		return NIL;
	}

	while (!at_eof(state) && state->error_message == NULL)
	{
		skip_ignored(state);
		if (peek_char(state, ')'))
			break;
		args = lappend(args, parse_argument(state));
	}

	if (!consume_char(state, ')'))
		parser_error(state, "expected ')' at position %d", state->pos);

	return args;
}

static GraphQLArgument *
parse_argument(GraphQLParserState *state)
{
	GraphQLArgument *arg;

	arg = gql_palloc0(state, sizeof(GraphQLArgument));
	arg->name = parse_name(state);
	if (!consume_char(state, ':'))
	{
		parser_error(state, "expected ':' after argument name at position %d", state->pos);
		return arg;
	}
	arg->value = parse_value(state);
	return arg;
}

static List *
parse_directives(GraphQLParserState *state)
{
	List	   *directives = NIL;

	while (peek_char(state, '@') && state->error_message == NULL)
		directives = lappend(directives, parse_directive(state));
	return directives;
}

static GraphQLDirective *
parse_directive(GraphQLParserState *state)
{
	GraphQLDirective *directive;

	directive = gql_palloc0(state, sizeof(GraphQLDirective));
	if (!consume_char(state, '@'))
	{
		parser_error(state, "expected '@' at position %d", state->pos);
		return directive;
	}
	directive->name = parse_name(state);
	if (peek_char(state, '('))
		directive->arguments = parse_arguments(state);
	return directive;
}

static GraphQLValue *
parse_value(GraphQLParserState *state)
{
	skip_ignored(state);
	if (state->pos >= state->length)
	{
		parser_error(state, "unexpected end of input while parsing value");
		return NULL;
	}

	if (state->input[state->pos] == '"')
		return parse_string_value(state);
	if (state->input[state->pos] == '[')
		return parse_list_value(state);
	if (state->input[state->pos] == '{')
		return parse_object_value(state);
	if (state->input[state->pos] == '$')
	{
		GraphQLValue *value = gql_palloc0(state, sizeof(GraphQLValue));

		state->pos++;
		value->kind = GRAPHQL_VALUE_VARIABLE;
		value->string_value = parse_name(state);
		return value;
	}
	if (state->input[state->pos] == '-' ||
		isdigit((unsigned char) state->input[state->pos]))
		return parse_number_value(state);
	else
	{
		char	   *name = parse_name(state);
		GraphQLValue *value = gql_palloc0(state, sizeof(GraphQLValue));

		if (name == NULL)
			return value;
		if (strcmp(name, "true") == 0 || strcmp(name, "false") == 0)
		{
			value->kind = GRAPHQL_VALUE_BOOL;
			value->bool_value = (strcmp(name, "true") == 0);
		}
		else if (strcmp(name, "null") == 0)
			value->kind = GRAPHQL_VALUE_NULL;
		else
		{
			value->kind = GRAPHQL_VALUE_ENUM;
			value->string_value = name;
		}
		return value;
	}
}

static GraphQLValue *
parse_number_value(GraphQLParserState *state)
{
	int			start;
	bool		is_float = false;
	int			len;
	char	   *raw;
	GraphQLValue *value;

	skip_ignored(state);
	start = state->pos;
	if (state->input[state->pos] == '-')
		state->pos++;
	while (state->pos < state->length &&
		   isdigit((unsigned char) state->input[state->pos]))
		state->pos++;
	if (state->pos < state->length && state->input[state->pos] == '.')
	{
		is_float = true;
		state->pos++;
		while (state->pos < state->length &&
			   isdigit((unsigned char) state->input[state->pos]))
			state->pos++;
	}

	len = state->pos - start;
	raw = MemoryContextAlloc(state->mcxt, len + 1);
	memcpy(raw, state->input + start, len);
	raw[len] = '\0';

	value = gql_palloc0(state, sizeof(GraphQLValue));
	if (is_float)
	{
		value->kind = GRAPHQL_VALUE_FLOAT;
		value->float_value = strtod(raw, NULL);
		value->string_value = raw;
	}
	else
	{
		value->kind = GRAPHQL_VALUE_INT;
		value->int_value = strtoll(raw, NULL, 10);
		value->string_value = raw;
	}
	return value;
}

static GraphQLValue *
parse_string_value(GraphQLParserState *state)
{
	StringInfoData buf;
	GraphQLValue *value;
	bool		terminated = false;

	initStringInfo(&buf);
	if (!consume_char(state, '"'))
	{
		parser_error(state, "expected string at position %d", state->pos);
		return NULL;
	}

	while (state->pos < state->length)
	{
		char ch = state->input[state->pos++];

		if (ch == '"')
		{
			terminated = true;
			break;
		}
		if (ch == '\\')
		{
			if (state->pos >= state->length)
			{
				parser_error(state, "unterminated escape sequence");
				pfree(buf.data);
				return NULL;
			}
			ch = state->input[state->pos++];
			switch (ch)
			{
				case '"':
				case '\\':
				case '/':
					appendStringInfoChar(&buf, ch);
					break;
				case 'b':
					appendStringInfoChar(&buf, '\b');
					break;
				case 'f':
					appendStringInfoChar(&buf, '\f');
					break;
				case 'n':
					appendStringInfoChar(&buf, '\n');
					break;
				case 'r':
					appendStringInfoChar(&buf, '\r');
					break;
				case 't':
					appendStringInfoChar(&buf, '\t');
					break;
				default:
					parser_error(state, "unsupported string escape '\\%c'", ch);
					pfree(buf.data);
					return NULL;
			}
		}
		else
			appendStringInfoChar(&buf, ch);
	}

	if (!terminated)
	{
		parser_error(state, "unterminated string literal");
		pfree(buf.data);
		return NULL;
	}

	value = gql_palloc0(state, sizeof(GraphQLValue));
	value->kind = GRAPHQL_VALUE_STRING;
	value->string_value = gql_pstrdup(state, buf.data);
	pfree(buf.data);
	return value;
}

static GraphQLValue *
parse_list_value(GraphQLParserState *state)
{
	GraphQLValue *value;

	value = gql_palloc0(state, sizeof(GraphQLValue));
	value->kind = GRAPHQL_VALUE_LIST;
	value->items = NIL;

	if (!consume_char(state, '['))
	{
		parser_error(state, "expected '[' at position %d", state->pos);
		return value;
	}

	while (!at_eof(state) && state->error_message == NULL)
	{
		skip_ignored(state);
		if (peek_char(state, ']'))
			break;
		value->items = lappend(value->items, parse_value(state));
	}

	if (!consume_char(state, ']'))
		parser_error(state, "expected ']' at position %d", state->pos);

	return value;
}

static GraphQLValue *
parse_object_value(GraphQLParserState *state)
{
	GraphQLValue *value;

	value = gql_palloc0(state, sizeof(GraphQLValue));
	value->kind = GRAPHQL_VALUE_OBJECT;
	value->items = NIL;

	if (!consume_char(state, '{'))
	{
		parser_error(state, "expected '{' at position %d", state->pos);
		return value;
	}

	while (!at_eof(state) && state->error_message == NULL)
	{
		skip_ignored(state);
		if (peek_char(state, '}'))
			break;
		value->items = lappend(value->items, parse_object_field(state));
	}

	if (!consume_char(state, '}'))
		parser_error(state, "expected '}' at position %d", state->pos);

	return value;
}

static GraphQLObjectField *
parse_object_field(GraphQLParserState *state)
{
	GraphQLObjectField *field;

	field = gql_palloc0(state, sizeof(GraphQLObjectField));
	field->name = parse_name(state);
	if (!consume_char(state, ':'))
	{
		parser_error(state, "expected ':' in object literal at position %d", state->pos);
		return field;
	}
	field->value = parse_value(state);
	return field;
}

static void
parser_error(GraphQLParserState *state, const char *fmt,...)
{
	va_list		args;
	StringInfoData buf;
	int			needed;

	if (state->error_message != NULL)
		return;

	initStringInfo(&buf);
	va_start(args, fmt);
	while ((needed = appendStringInfoVA(&buf, fmt, args)) != 0)
	{
		enlargeStringInfo(&buf, needed);
		va_end(args);
		va_start(args, fmt);
	}
	va_end(args);
	state->error_message = psprintf("GraphQL parse error: %s", buf.data);
	pfree(buf.data);
}

static void *
gql_palloc0(GraphQLParserState *state, Size size)
{
	return MemoryContextAllocZero(state->mcxt, size);
}

static char *
gql_pstrdup(GraphQLParserState *state, const char *value)
{
	return MemoryContextStrdup(state->mcxt, value);
}

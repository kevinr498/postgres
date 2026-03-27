/*-------------------------------------------------------------------------
 *
 * policy.c
 *	  Config-backed GraphQL role policies.
 *
 * Policy file syntax:
 *	  role <role_name>
 *	  table <schema>.<table> <select,insert,update,delete>
 *	  column <schema>.<table>.<column> <select,insert,update>
 *	  row <schema>.<table> <predicate text...>
 *
 * Portions Copyright (c) 2026, PostgreSQL Global Development Group
 *
 *-------------------------------------------------------------------------
 */

#include "postgres.h"

#include <sys/stat.h>

#include "graphql/graphql.h"

#include "miscadmin.h"
#include "port.h"
#include "storage/fd.h"
#include "utils/builtins.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/varlena.h"

#define GRAPHQL_POLICY_FILENAME "graphql.policies"

typedef struct GraphQLTablePolicy
{
	char	   *schema_name;
	char	   *relation_name;
	int			allowed_privileges;
} GraphQLTablePolicy;

typedef struct GraphQLColumnPolicy
{
	char	   *schema_name;
	char	   *relation_name;
	char	   *column_name;
	int			allowed_privileges;
} GraphQLColumnPolicy;

typedef struct GraphQLRowPolicy
{
	char	   *schema_name;
	char	   *relation_name;
	char	   *predicate;
} GraphQLRowPolicy;

typedef struct GraphQLRolePolicy
{
	char	   *role_name;
	List	   *table_policies;
	List	   *column_policies;
	List	   *row_policies;
} GraphQLRolePolicy;

typedef struct GraphQLPolicyCache
{
	MemoryContext mcxt;
	char	   *path;
	time_t		mtime;
	List	   *roles;
} GraphQLPolicyCache;

static MemoryContext GraphQLPolicyContext = NULL;
static GraphQLPolicyCache *GraphQLPolicies = NULL;

static void GraphQLEnsurePolicyCacheLoaded(void);
static GraphQLPolicyCache *GraphQLLoadPolicyFile(const char *path, time_t mtime);
static char *GraphQLPolicyFilePath(void);
static char *trim_whitespace(char *str);
static GraphQLRolePolicy *find_role_policy(List *roles, const char *role_name);
static int	parse_privilege_list(char *value, bool allow_delete);
static bool split_qualified_name(char *value, int expected_parts, char **parts);
static bool match_relation_policy_name(Oid relid, const char *schema_name,
									   const char *relation_name);
static bool match_column_policy_name(Oid relid, AttrNumber attnum,
									 const char *schema_name,
									 const char *relation_name,
									 const char *column_name);

bool
GraphQLPolicyAllowsRelationAction(Oid relid, Oid roleid,
								  GraphQLPolicyPrivilege privilege)
{
	const char *role_name;
	GraphQLRolePolicy *role_policy;
	ListCell   *lc;

	GraphQLEnsurePolicyCacheLoaded();

	if (GraphQLPolicies == NULL)
		return true;

	role_name = GetUserNameFromId(roleid, true);
	if (role_name == NULL)
		return true;

	role_policy = find_role_policy(GraphQLPolicies->roles, role_name);
	if (role_policy == NULL)
		return true;

	foreach(lc, role_policy->table_policies)
	{
		GraphQLTablePolicy *policy = lfirst(lc);

		if (!match_relation_policy_name(relid,
										policy->schema_name,
										policy->relation_name))
			continue;

		return (policy->allowed_privileges & privilege) != 0;
	}

	return true;
}

bool
GraphQLPolicyAllowsColumnAction(Oid relid, AttrNumber attnum, Oid roleid,
								GraphQLPolicyPrivilege privilege)
{
	const char *role_name;
	GraphQLRolePolicy *role_policy;
	ListCell   *lc;

	if (!GraphQLPolicyAllowsRelationAction(relid, roleid, privilege))
		return false;

	GraphQLEnsurePolicyCacheLoaded();

	if (GraphQLPolicies == NULL)
		return true;

	role_name = GetUserNameFromId(roleid, true);
	if (role_name == NULL)
		return true;

	role_policy = find_role_policy(GraphQLPolicies->roles, role_name);
	if (role_policy == NULL)
		return true;

	foreach(lc, role_policy->column_policies)
	{
		GraphQLColumnPolicy *policy = lfirst(lc);

		if (!match_column_policy_name(relid, attnum,
									  policy->schema_name,
									  policy->relation_name,
									  policy->column_name))
			continue;

		return (policy->allowed_privileges & privilege) != 0;
	}

	return true;
}

bool
GraphQLPolicyHasRowFilter(Oid relid, Oid roleid)
{
	return GraphQLPolicyGetRowFilter(relid, roleid) != NULL;
}

const char *
GraphQLPolicyGetRowFilter(Oid relid, Oid roleid)
{
	const char *role_name;
	GraphQLRolePolicy *role_policy;
	ListCell   *lc;

	GraphQLEnsurePolicyCacheLoaded();

	if (GraphQLPolicies == NULL)
		return NULL;

	role_name = GetUserNameFromId(roleid, true);
	if (role_name == NULL)
		return NULL;

	role_policy = find_role_policy(GraphQLPolicies->roles, role_name);
	if (role_policy == NULL)
		return NULL;

	foreach(lc, role_policy->row_policies)
	{
		GraphQLRowPolicy *policy = lfirst(lc);

		if (match_relation_policy_name(relid,
									   policy->schema_name,
									   policy->relation_name))
			return policy->predicate;
	}

	return NULL;
}

static void
GraphQLEnsurePolicyCacheLoaded(void)
{
	char	   *path;
	struct stat st;

	path = GraphQLPolicyFilePath();
	if (path == NULL)
		return;

	if (stat(path, &st) != 0)
	{
		if (GraphQLPolicyContext != NULL)
		{
			MemoryContextDelete(GraphQLPolicyContext);
			GraphQLPolicyContext = NULL;
			GraphQLPolicies = NULL;
		}
		pfree(path);
		return;
	}

	if (GraphQLPolicies != NULL &&
		GraphQLPolicies->mtime == st.st_mtime &&
		strcmp(GraphQLPolicies->path, path) == 0)
	{
		pfree(path);
		return;
	}

	if (GraphQLPolicyContext != NULL)
	{
		MemoryContextDelete(GraphQLPolicyContext);
		GraphQLPolicyContext = NULL;
		GraphQLPolicies = NULL;
	}

	GraphQLPolicyContext = AllocSetContextCreate(TopMemoryContext,
												 "GraphQL policy cache",
												 ALLOCSET_START_SMALL_SIZES);
	GraphQLPolicies = GraphQLLoadPolicyFile(path, st.st_mtime);
	pfree(path);
}

static GraphQLPolicyCache *
GraphQLLoadPolicyFile(const char *path, time_t mtime)
{
	MemoryContext oldcxt;
	GraphQLPolicyCache *cache;
	FILE	   *file;
	char		linebuf[8192];
	int			lineno = 0;
	GraphQLRolePolicy *current_role = NULL;

	oldcxt = MemoryContextSwitchTo(GraphQLPolicyContext);

	cache = palloc0(sizeof(GraphQLPolicyCache));
	cache->mcxt = GraphQLPolicyContext;
	cache->path = pstrdup(path);
	cache->mtime = mtime;
	cache->roles = NIL;

	file = AllocateFile(path, "r");
	if (file == NULL)
		ereport(ERROR,
				errcode_for_file_access(),
				errmsg("could not open GraphQL policy file \"%s\": %m", path));

	while (fgets(linebuf, sizeof(linebuf), file) != NULL)
	{
		char	   *line;
		char	   *kind;
		char	   *arg1;
		char	   *arg2;
		char	   *comment;

		lineno++;
		line = trim_whitespace(linebuf);
		if (*line == '\0' || *line == '#')
			continue;

		comment = strchr(line, '#');
		if (comment != NULL)
		{
			*comment = '\0';
			line = trim_whitespace(line);
			if (*line == '\0')
				continue;
		}

		kind = strtok(line, " \t");
		arg1 = strtok(NULL, " \t");
		arg2 = strtok(NULL, "");

		if (kind == NULL || arg1 == NULL)
			ereport(ERROR,
					errcode(ERRCODE_CONFIG_FILE_ERROR),
					errmsg("invalid GraphQL policy line %d in \"%s\"", lineno, path));

		if (pg_strcasecmp(kind, "role") == 0)
		{
			current_role = palloc0(sizeof(GraphQLRolePolicy));
			current_role->role_name = pstrdup(arg1);
			current_role->table_policies = NIL;
			current_role->column_policies = NIL;
			current_role->row_policies = NIL;
			cache->roles = lappend(cache->roles, current_role);
			continue;
		}

		if (current_role == NULL)
			ereport(ERROR,
					errcode(ERRCODE_CONFIG_FILE_ERROR),
					errmsg("GraphQL policy line %d in \"%s\" appears before any role declaration",
						   lineno, path));

		if (pg_strcasecmp(kind, "table") == 0)
		{
			GraphQLTablePolicy *policy;
			char	   *parts[2];
			char	   *qualified = pstrdup(arg1);
			char	   *privileges = arg2 ? trim_whitespace(arg2) : NULL;

			if (privileges == NULL || *privileges == '\0' ||
				!split_qualified_name(qualified, 2, parts))
				ereport(ERROR,
						errcode(ERRCODE_CONFIG_FILE_ERROR),
						errmsg("invalid table policy line %d in \"%s\"", lineno, path));

			policy = palloc0(sizeof(GraphQLTablePolicy));
			policy->schema_name = pstrdup(parts[0]);
			policy->relation_name = pstrdup(parts[1]);
			policy->allowed_privileges = parse_privilege_list(privileges, true);
			current_role->table_policies = lappend(current_role->table_policies, policy);
			continue;
		}

		if (pg_strcasecmp(kind, "column") == 0)
		{
			GraphQLColumnPolicy *policy;
			char	   *parts[3];
			char	   *qualified = pstrdup(arg1);
			char	   *privileges = arg2 ? trim_whitespace(arg2) : NULL;

			if (privileges == NULL || *privileges == '\0' ||
				!split_qualified_name(qualified, 3, parts))
				ereport(ERROR,
						errcode(ERRCODE_CONFIG_FILE_ERROR),
						errmsg("invalid column policy line %d in \"%s\"", lineno, path));

			policy = palloc0(sizeof(GraphQLColumnPolicy));
			policy->schema_name = pstrdup(parts[0]);
			policy->relation_name = pstrdup(parts[1]);
			policy->column_name = pstrdup(parts[2]);
			policy->allowed_privileges = parse_privilege_list(privileges, false);
			current_role->column_policies = lappend(current_role->column_policies, policy);
			continue;
		}

		if (pg_strcasecmp(kind, "row") == 0)
		{
			GraphQLRowPolicy *policy;
			char	   *parts[2];
			char	   *qualified = pstrdup(arg1);
			char	   *predicate = arg2 ? trim_whitespace(arg2) : NULL;

			if (predicate == NULL || *predicate == '\0' ||
				!split_qualified_name(qualified, 2, parts))
				ereport(ERROR,
						errcode(ERRCODE_CONFIG_FILE_ERROR),
						errmsg("invalid row policy line %d in \"%s\"", lineno, path));

			policy = palloc0(sizeof(GraphQLRowPolicy));
			policy->schema_name = pstrdup(parts[0]);
			policy->relation_name = pstrdup(parts[1]);
			policy->predicate = pstrdup(predicate);
			current_role->row_policies = lappend(current_role->row_policies, policy);
			continue;
		}

		ereport(ERROR,
				errcode(ERRCODE_CONFIG_FILE_ERROR),
				errmsg("unknown GraphQL policy directive \"%s\" at line %d in \"%s\"",
					   kind, lineno, path));
	}

	if (FreeFile(file))
		ereport(ERROR,
				errcode_for_file_access(),
				errmsg("could not close GraphQL policy file \"%s\": %m", path));

	MemoryContextSwitchTo(oldcxt);
	return cache;
}

static char *
GraphQLPolicyFilePath(void)
{
	char	   *path;

	if (DataDir == NULL || *DataDir == '\0')
		return NULL;

	path = psprintf("%s/%s", DataDir, GRAPHQL_POLICY_FILENAME);
	canonicalize_path(path);
	return path;
}

static char *
trim_whitespace(char *str)
{
	char	   *end;

	while (*str && isspace((unsigned char) *str))
		str++;

	end = str + strlen(str);
	while (end > str && isspace((unsigned char) *(end - 1)))
		end--;
	*end = '\0';

	return str;
}

static GraphQLRolePolicy *
find_role_policy(List *roles, const char *role_name)
{
	ListCell   *lc;

	foreach(lc, roles)
	{
		GraphQLRolePolicy *role = lfirst(lc);

		if (strcmp(role->role_name, role_name) == 0)
			return role;
	}

	return NULL;
}

static int
parse_privilege_list(char *value, bool allow_delete)
{
	List	   *privileges = NIL;
	ListCell   *lc;
	int			mask = 0;

	if (!SplitIdentifierString(value, ',', &privileges))
		ereport(ERROR,
				errcode(ERRCODE_CONFIG_FILE_ERROR),
				errmsg("invalid GraphQL privilege list \"%s\"", value));

	foreach(lc, privileges)
	{
		char	   *token = lfirst(lc);

		if (pg_strcasecmp(token, "select") == 0)
			mask |= GRAPHQL_POLICY_SELECT;
		else if (pg_strcasecmp(token, "insert") == 0)
			mask |= GRAPHQL_POLICY_INSERT;
		else if (pg_strcasecmp(token, "update") == 0)
			mask |= GRAPHQL_POLICY_UPDATE;
		else if (allow_delete && pg_strcasecmp(token, "delete") == 0)
			mask |= GRAPHQL_POLICY_DELETE;
		else
			ereport(ERROR,
					errcode(ERRCODE_CONFIG_FILE_ERROR),
					errmsg("invalid GraphQL privilege \"%s\"", token));
	}

	list_free(privileges);
	return mask;
}

static bool
split_qualified_name(char *value, int expected_parts, char **parts)
{
	int			i;
	char	   *cursor = value;

	for (i = 0; i < expected_parts; i++)
	{
		parts[i] = cursor;
		if (i == expected_parts - 1)
			return strchr(cursor, '.') == NULL;
		cursor = strchr(cursor, '.');
		if (cursor == NULL)
			return false;
		*cursor = '\0';
		cursor++;
	}

	return false;
}

static bool
match_relation_policy_name(Oid relid, const char *schema_name,
						   const char *relation_name)
{
	char	   *actual_schema = get_namespace_name(get_rel_namespace(relid));
	char	   *actual_relname = get_rel_name(relid);

	if (actual_schema == NULL || actual_relname == NULL)
		return false;

	return strcmp(actual_schema, schema_name) == 0 &&
		strcmp(actual_relname, relation_name) == 0;
}

static bool
match_column_policy_name(Oid relid, AttrNumber attnum,
						 const char *schema_name,
						 const char *relation_name,
						 const char *column_name)
{
	char	   *actual_attname;

	if (!match_relation_policy_name(relid, schema_name, relation_name))
		return false;

	actual_attname = get_attname(relid, attnum, true);
	if (actual_attname == NULL)
		return false;

	return strcmp(actual_attname, column_name) == 0;
}

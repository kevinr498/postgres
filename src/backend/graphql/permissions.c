/*-------------------------------------------------------------------------
 *
 * permissions.c
 *	  GraphQL-facing permission helpers.
 *
 * Portions Copyright (c) 2026, PostgreSQL Global Development Group
 *
 *-------------------------------------------------------------------------
 */

#include "postgres.h"

#include "graphql/graphql.h"

#include "catalog/catalog.h"
#include "catalog/namespace.h"
#include "utils/acl.h"
#include "utils/lsyscache.h"
#include "utils/rls.h"

bool
GraphQLRelationIsSupported(char relkind)
{
	switch (relkind)
	{
		case RELKIND_RELATION:
		case RELKIND_PARTITIONED_TABLE:
		case RELKIND_VIEW:
		case RELKIND_MATVIEW:
		case RELKIND_FOREIGN_TABLE:
			return true;
		default:
			return false;
	}
}

bool
GraphQLGetRelationPermissions(Oid relid, Oid roleid,
								 GraphQLRelationPermissions *perms)
{
	Oid			namespace_id;

	if (perms == NULL)
		return false;

	memset(perms, 0, sizeof(*perms));

	namespace_id = get_rel_namespace(relid);
	if (!OidIsValid(namespace_id) ||
		IsCatalogNamespace(namespace_id) ||
		IsToastNamespace(namespace_id) ||
		isAnyTempNamespace(namespace_id))
		return false;

	perms->selectable =
		(pg_class_aclmask(relid, roleid, ACL_SELECT, ACLMASK_ANY) != 0) ||
		(pg_attribute_aclcheck_all(relid, roleid, ACL_SELECT, ACLMASK_ANY) == ACLCHECK_OK);
	perms->insertable =
		(pg_class_aclmask(relid, roleid, ACL_INSERT, ACLMASK_ANY) != 0);
	perms->updatable =
		(pg_class_aclmask(relid, roleid, ACL_UPDATE, ACLMASK_ANY) != 0) ||
		(pg_attribute_aclcheck_all(relid, roleid, ACL_UPDATE, ACLMASK_ANY) == ACLCHECK_OK);
	perms->deletable =
		(pg_class_aclmask(relid, roleid, ACL_DELETE, ACLMASK_ANY) != 0);
	perms->row_security_enabled =
		(check_enable_rls(relid, roleid, true) == RLS_ENABLED);
	perms->selectable = perms->selectable &&
		GraphQLPolicyAllowsRelationAction(relid, roleid, GRAPHQL_POLICY_SELECT);
	perms->insertable = perms->insertable &&
		GraphQLPolicyAllowsRelationAction(relid, roleid, GRAPHQL_POLICY_INSERT);
	perms->updatable = perms->updatable &&
		GraphQLPolicyAllowsRelationAction(relid, roleid, GRAPHQL_POLICY_UPDATE);
	perms->deletable = perms->deletable &&
		GraphQLPolicyAllowsRelationAction(relid, roleid, GRAPHQL_POLICY_DELETE);
	perms->row_security_enabled = perms->row_security_enabled ||
		GraphQLPolicyHasRowFilter(relid, roleid);

	return perms->selectable || perms->insertable ||
		perms->updatable || perms->deletable;
}

bool
GraphQLColumnIsSelectable(Oid relid, AttrNumber attnum, Oid roleid)
{
	if (pg_class_aclmask(relid, roleid, ACL_SELECT, ACLMASK_ANY) != 0)
		return GraphQLPolicyAllowsColumnAction(relid, attnum, roleid,
											   GRAPHQL_POLICY_SELECT);

	return pg_attribute_aclcheck(relid, attnum, roleid, ACL_SELECT) == ACLCHECK_OK &&
		GraphQLPolicyAllowsColumnAction(relid, attnum, roleid,
										GRAPHQL_POLICY_SELECT);
}

bool
GraphQLColumnIsInsertable(Oid relid, AttrNumber attnum, Oid roleid)
{
	if (pg_class_aclmask(relid, roleid, ACL_INSERT, ACLMASK_ANY) != 0)
		return GraphQLPolicyAllowsColumnAction(relid, attnum, roleid,
											   GRAPHQL_POLICY_INSERT);

	return pg_attribute_aclcheck(relid, attnum, roleid, ACL_INSERT) == ACLCHECK_OK &&
		GraphQLPolicyAllowsColumnAction(relid, attnum, roleid,
										GRAPHQL_POLICY_INSERT);
}

bool
GraphQLColumnIsUpdatable(Oid relid, AttrNumber attnum, Oid roleid)
{
	if (pg_class_aclmask(relid, roleid, ACL_UPDATE, ACLMASK_ANY) != 0)
		return GraphQLPolicyAllowsColumnAction(relid, attnum, roleid,
											   GRAPHQL_POLICY_UPDATE);

	return pg_attribute_aclcheck(relid, attnum, roleid, ACL_UPDATE) == ACLCHECK_OK &&
		GraphQLPolicyAllowsColumnAction(relid, attnum, roleid,
										GRAPHQL_POLICY_UPDATE);
}

/*-------------------------------------------------------------------------
 *
 * schema.c
 *	  Catalog-driven GraphQL schema snapshots.
 *
 * Portions Copyright (c) 2026, PostgreSQL Global Development Group
 *
 *-------------------------------------------------------------------------
 */

#include "postgres.h"

#include "graphql/graphql.h"

#include "access/heapam.h"
#include "access/table.h"
#include "catalog/catalog.h"
#include "catalog/namespace.h"
#include "catalog/pg_class.h"
#include "catalog/pg_constraint.h"
#include "catalog/pg_enum.h"
#include "catalog/pg_type.h"
#include "catalog/pg_type_d.h"
#include "utils/catcache.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/lsyscache.h"
#include "utils/timestamp.h"

static MemoryContext GraphQLCacheContext = NULL;
static MemoryContext GraphQLSchemaContext = NULL;
static GraphQLSchema *CachedSchema = NULL;

static GraphQLSchema *BuildGraphQLSchemaSnapshot(Oid roleid);
static GraphQLTypeInfo *BuildTypeInfo(GraphQLSchema *schema, Relation rel, Oid roleid);
static void BuildRelationships(GraphQLSchema *schema);
static GraphQLTypeInfo *FindTypeByRelid(List *types, Oid relid);
static GraphQLNamedTypeInfo *FindNamedTypeByOid(List *types, Oid typeid);
static GraphQLNamedTypeInfo *GetOrCreateNamedTypeInfo(GraphQLSchema *schema, Oid typeid);
static GraphQLNamedTypeInfo *BuildNamedTypeInfo(GraphQLSchema *schema, Oid typeid);
static List *LoadEnumValues(MemoryContext mcxt, Oid enumTypeId);
static GraphQLTypeMappingKind ResolveTypeMappingKind(Oid typeid, Oid baseTypeId,
													 char typtype);
static char *MakeGraphQLSafeName(MemoryContext mcxt, const char *name);
static char *BuildGraphQLTypeName(GraphQLSchema *schema, Oid typeid, Oid baseTypeId,
								  Oid elementTypeId,
								  GraphQLTypeMappingKind mappingKind,
								  const char *pgName);
static char *BuildGraphQLInputTypeName(GraphQLSchema *schema, Oid typeid, Oid baseTypeId,
									   Oid elementTypeId,
									   GraphQLTypeMappingKind mappingKind,
									   const char *pgName);
static void EnsureBuiltInInputSupport(GraphQLSchema *schema);
static void EnsureNamedEnumType(GraphQLSchema *schema,
								const char *graphql_name,
								const char *graphql_input_name,
								const char *const *values,
								int nvalues);
static void BuildInputObjects(GraphQLSchema *schema, GraphQLTypeInfo *typeInfo);
static void AddInputObjectField(GraphQLInputObjectInfo *inputObject,
								MemoryContext mcxt,
								AttrNumber attnum,
								const char *field_name,
								const char *graphql_type_name,
								bool not_null,
								bool is_list);
static bool ForeignKeyIsUnique(Relation constraintRel, Oid relid,
							   AttrNumber *conkey, int numkeys);
static bool ConstraintKeysMatch(TupleDesc tupleDesc, HeapTuple tuple,
								AttrNumber attributeNumber,
								AttrNumber *expected, int expected_nkeys);
static char *MakeOutboundRelationshipName(MemoryContext mcxt, Oid constraintId,
										  Oid targetRelid);
static char *MakeInboundRelationshipName(MemoryContext mcxt, Oid sourceRelid,
										 bool isArray);

GraphQLSchema *
GetGraphQLSchemaSnapshot(Oid roleid)
{
	if (GraphQLCacheContext == NULL)
	{
		if (CacheMemoryContext == NULL)
			CreateCacheMemoryContext();

		GraphQLCacheContext = AllocSetContextCreate(CacheMemoryContext,
													"GraphQL cache",
													ALLOCSET_START_SMALL_SIZES);
	}

	if (CachedSchema != NULL &&
		!GraphQLSchemaCacheIsDirty() &&
		CachedSchema->role_id == roleid)
		return CachedSchema;

	if (GraphQLSchemaContext != NULL)
	{
		MemoryContextDelete(GraphQLSchemaContext);
		GraphQLSchemaContext = NULL;
		CachedSchema = NULL;
	}

	GraphQLSchemaContext = AllocSetContextCreate(GraphQLCacheContext,
												 "GraphQL schema snapshot",
												 ALLOCSET_START_SMALL_SIZES);
	CachedSchema = BuildGraphQLSchemaSnapshot(roleid);
	GraphQLMarkSchemaCacheClean();

	return CachedSchema;
}

static GraphQLSchema *
BuildGraphQLSchemaSnapshot(Oid roleid)
{
	GraphQLSchema *schema;
	Relation	classRel;
	TableScanDesc scan;
	HeapTuple	tuple;
	MemoryContext oldcxt;

	oldcxt = MemoryContextSwitchTo(GraphQLSchemaContext);

	schema = palloc0(sizeof(GraphQLSchema));
	schema->mcxt = GraphQLSchemaContext;
	schema->generation = GraphQLGetSchemaCacheGeneration();
	schema->built_at = GetCurrentTimestamp();
	schema->role_id = roleid;
	schema->named_types = NIL;
	schema->input_objects = NIL;
	schema->types = NIL;

	EnsureBuiltInInputSupport(schema);

	classRel = table_open(RelationRelationId, AccessShareLock);
	scan = table_beginscan_catalog(classRel, 0, NULL);

	while (HeapTupleIsValid(tuple = heap_getnext(scan, ForwardScanDirection)))
	{
		Form_pg_class classForm = (Form_pg_class) GETSTRUCT(tuple);
		GraphQLRelationPermissions perms;
		Relation	userRel;
		GraphQLTypeInfo *typeInfo;

		if (!GraphQLRelationIsSupported(classForm->relkind))
			continue;

		if (IsCatalogNamespace(classForm->relnamespace) ||
			IsToastNamespace(classForm->relnamespace) ||
			isAnyTempNamespace(classForm->relnamespace))
			continue;

		if (!GraphQLGetRelationPermissions(classForm->oid, roleid, &perms))
			continue;

		userRel = try_table_open(classForm->oid, AccessShareLock);
		if (userRel == NULL)
			continue;

		typeInfo = BuildTypeInfo(schema, userRel, roleid);
		table_close(userRel, AccessShareLock);

		if (typeInfo != NULL)
		{
			schema->types = lappend(schema->types, typeInfo);
			BuildInputObjects(schema, typeInfo);
		}
	}

	table_endscan(scan);
	table_close(classRel, AccessShareLock);

	BuildRelationships(schema);

	MemoryContextSwitchTo(oldcxt);
	return schema;
}

static GraphQLTypeInfo *
BuildTypeInfo(GraphQLSchema *schema, Relation rel, Oid roleid)
{
	GraphQLTypeInfo *typeInfo;
	GraphQLRelationPermissions perms;
	TupleDesc	tupdesc;
	int			i;

	if (!GraphQLGetRelationPermissions(RelationGetRelid(rel), roleid, &perms))
		return NULL;

	typeInfo = palloc0(sizeof(GraphQLTypeInfo));
	typeInfo->relid = RelationGetRelid(rel);
	typeInfo->namespace_id = RelationGetNamespace(rel);
	typeInfo->relkind = rel->rd_rel->relkind;
	typeInfo->schema_name = pstrdup(get_namespace_name(typeInfo->namespace_id));
	typeInfo->relation_name = pstrdup(RelationGetRelationName(rel));
	typeInfo->graphql_name = pstrdup(RelationGetRelationName(rel));
	typeInfo->selectable = perms.selectable;
	typeInfo->insertable = perms.insertable;
	typeInfo->updatable = perms.updatable;
	typeInfo->deletable = perms.deletable;
	typeInfo->row_security_enabled = perms.row_security_enabled;
	typeInfo->filter_input_name = psprintf("%sFilterInput", typeInfo->graphql_name);
	typeInfo->insert_input_name = psprintf("%sInsertInput", typeInfo->graphql_name);
	typeInfo->update_input_name = psprintf("%sUpdateInput", typeInfo->graphql_name);
	typeInfo->order_by_input_name = psprintf("%sOrderByInput", typeInfo->graphql_name);
	typeInfo->columns = NIL;
	typeInfo->relationships = NIL;

	tupdesc = RelationGetDescr(rel);
	for (i = 0; i < tupdesc->natts; i++)
		{
			Form_pg_attribute attr = TupleDescAttr(tupdesc, i);
			GraphQLColumnInfo *columnInfo;
			GraphQLNamedTypeInfo *namedType;
			bool		selectable;
			bool		insertable;
			bool		updatable;

		if (attr->attisdropped || attr->attnum <= InvalidAttrNumber)
			continue;

		selectable = GraphQLColumnIsSelectable(typeInfo->relid, attr->attnum, roleid);
		insertable = GraphQLColumnIsInsertable(typeInfo->relid, attr->attnum, roleid);
		updatable = GraphQLColumnIsUpdatable(typeInfo->relid, attr->attnum, roleid);

		if (!selectable && !insertable && !updatable)
			continue;

		columnInfo = palloc0(sizeof(GraphQLColumnInfo));
		columnInfo->attnum = attr->attnum;
		columnInfo->column_name = pstrdup(NameStr(attr->attname));
		columnInfo->graphql_name = pstrdup(NameStr(attr->attname));
		columnInfo->type_id = attr->atttypid;
		columnInfo->base_type_id = getBaseType(attr->atttypid);
		columnInfo->element_type_id = get_element_type(attr->atttypid);
		columnInfo->type_mod = attr->atttypmod;
		columnInfo->typtype = get_typtype(attr->atttypid);
		namedType = GetOrCreateNamedTypeInfo(schema, attr->atttypid);
		columnInfo->typcategory = namedType->typcategory;
		columnInfo->mapping_kind = namedType->mapping_kind;
		columnInfo->graphql_type_name = pstrdup(namedType->graphql_name);
		columnInfo->graphql_input_type_name = pstrdup(namedType->graphql_input_name);
		if (!OidIsValid(columnInfo->element_type_id))
			columnInfo->element_type_id = namedType->element_type_id;
		columnInfo->not_null = attr->attnotnull;
		columnInfo->selectable = selectable;
		columnInfo->insertable = insertable;
		columnInfo->updatable = updatable;

		typeInfo->columns = lappend(typeInfo->columns, columnInfo);
	}

	return typeInfo;
}

static GraphQLNamedTypeInfo *
FindNamedTypeByOid(List *types, Oid typeid)
{
	ListCell   *lc;

	foreach(lc, types)
	{
		GraphQLNamedTypeInfo *typeInfo = lfirst(lc);

		if (typeInfo->type_id == typeid)
			return typeInfo;
	}

	return NULL;
}

static GraphQLNamedTypeInfo *
GetOrCreateNamedTypeInfo(GraphQLSchema *schema, Oid typeid)
{
	GraphQLNamedTypeInfo *typeInfo;

	typeInfo = FindNamedTypeByOid(schema->named_types, typeid);
	if (typeInfo != NULL)
		return typeInfo;

	typeInfo = BuildNamedTypeInfo(schema, typeid);
	schema->named_types = lappend(schema->named_types, typeInfo);
	return typeInfo;
}

static GraphQLNamedTypeInfo *
BuildNamedTypeInfo(GraphQLSchema *schema, Oid typeid)
{
	HeapTuple	typeTuple;
	Form_pg_type typeForm;
	GraphQLNamedTypeInfo *typeInfo;
	Oid			baseTypeId;
	Oid			elementTypeId;
	char		typtype;
	char		typcategory;
	const char *schemaName;
	const char *pgName;
	int32		baseTypmod = -1;

	typeTuple = SearchSysCache1(TYPEOID, ObjectIdGetDatum(typeid));
	if (!HeapTupleIsValid(typeTuple))
		elog(ERROR, "cache lookup failed for type %u", typeid);

	typeForm = (Form_pg_type) GETSTRUCT(typeTuple);
	baseTypeId = getBaseTypeAndTypmod(typeid, &baseTypmod);
	elementTypeId = get_element_type(typeid);
	if (!OidIsValid(elementTypeId) && baseTypeId != typeid)
		elementTypeId = get_element_type(baseTypeId);
	typtype = typeForm->typtype;
	typcategory = typeForm->typcategory;
	schemaName = get_namespace_name(typeForm->typnamespace);
	pgName = NameStr(typeForm->typname);

	typeInfo = palloc0(sizeof(GraphQLNamedTypeInfo));
	typeInfo->type_id = typeid;
	typeInfo->base_type_id = baseTypeId;
	typeInfo->element_type_id = elementTypeId;
	typeInfo->typtype = typtype;
	typeInfo->typcategory = typcategory;
	typeInfo->mapping_kind = ResolveTypeMappingKind(typeid, baseTypeId, typtype);
	typeInfo->schema_name = pstrdup(schemaName ? schemaName : "public");
	typeInfo->pg_name = pstrdup(pgName);
	typeInfo->graphql_name = BuildGraphQLTypeName(schema, typeid, baseTypeId,
												  elementTypeId,
												  typeInfo->mapping_kind,
												  pgName);
	typeInfo->graphql_input_name = BuildGraphQLInputTypeName(schema, typeid, baseTypeId,
															 elementTypeId,
															 typeInfo->mapping_kind,
															 pgName);

	if (typeInfo->mapping_kind == GRAPHQL_TYPE_ENUM)
		typeInfo->enum_values = LoadEnumValues(schema->mcxt, baseTypeId);

	ReleaseSysCache(typeTuple);
	return typeInfo;
}

static List *
LoadEnumValues(MemoryContext mcxt, Oid enumTypeId)
{
	List	   *values = NIL;
	Relation	enumRel;
	TableScanDesc scan;
	HeapTuple	tuple;
	MemoryContext oldcxt;

	oldcxt = MemoryContextSwitchTo(mcxt);
	enumRel = table_open(EnumRelationId, AccessShareLock);
	scan = table_beginscan_catalog(enumRel, 0, NULL);

	while (HeapTupleIsValid(tuple = heap_getnext(scan, ForwardScanDirection)))
	{
		Form_pg_enum enumForm = (Form_pg_enum) GETSTRUCT(tuple);
		GraphQLEnumValueInfo *valueInfo;

		if (enumForm->enumtypid != enumTypeId)
			continue;

		valueInfo = palloc0(sizeof(GraphQLEnumValueInfo));
		valueInfo->label = MakeGraphQLSafeName(mcxt, NameStr(enumForm->enumlabel));
		values = lappend(values, valueInfo);
	}

	table_endscan(scan);
	table_close(enumRel, AccessShareLock);
	MemoryContextSwitchTo(oldcxt);
	return values;
}

static GraphQLTypeMappingKind
ResolveTypeMappingKind(Oid typeid, Oid baseTypeId, char typtype)
{
	Oid			resolvedTypeId = (baseTypeId != InvalidOid) ? baseTypeId : typeid;

	if (OidIsValid(get_element_type(typeid)) || OidIsValid(get_element_type(resolvedTypeId)))
		return GRAPHQL_TYPE_ARRAY;
	if (resolvedTypeId == JSONOID || resolvedTypeId == JSONBOID)
		return GRAPHQL_TYPE_JSON;
	switch (get_typtype(resolvedTypeId))
	{
		case TYPTYPE_ENUM:
			return GRAPHQL_TYPE_ENUM;
		case TYPTYPE_RANGE:
			return GRAPHQL_TYPE_RANGE;
		case TYPTYPE_COMPOSITE:
			return GRAPHQL_TYPE_COMPOSITE;
		default:
			break;
	}
	if (typtype == TYPTYPE_DOMAIN)
		return ResolveTypeMappingKind(resolvedTypeId, resolvedTypeId, get_typtype(resolvedTypeId));
	return GRAPHQL_TYPE_SCALAR;
}

static char *
MakeGraphQLSafeName(MemoryContext mcxt, const char *name)
{
	MemoryContext oldcxt;
	StringInfoData buf;
	const unsigned char *ptr;

	oldcxt = MemoryContextSwitchTo(mcxt);
	initStringInfo(&buf);

	if (name == NULL || *name == '\0')
		appendStringInfoString(&buf, "Anonymous");
	else
	{
		for (ptr = (const unsigned char *) name; *ptr != '\0'; ptr++)
		{
			if ((*ptr >= 'A' && *ptr <= 'Z') ||
				(*ptr >= 'a' && *ptr <= 'z') ||
				(*ptr >= '0' && *ptr <= '9') ||
				*ptr == '_')
				appendStringInfoChar(&buf, (char) *ptr);
			else
				appendStringInfoChar(&buf, '_');
		}
		if (buf.data[0] >= '0' && buf.data[0] <= '9')
			buf.data[0] = '_';
	}

	MemoryContextSwitchTo(oldcxt);
	return buf.data;
}

static char *
BuildGraphQLTypeName(GraphQLSchema *schema, Oid typeid, Oid baseTypeId,
					 Oid elementTypeId,
					 GraphQLTypeMappingKind mappingKind,
					 const char *pgName)
{
	switch (mappingKind)
	{
		case GRAPHQL_TYPE_ARRAY:
		{
			GraphQLNamedTypeInfo *elementType =
				GetOrCreateNamedTypeInfo(schema,
										 OidIsValid(elementTypeId) ? elementTypeId : typeid);
			return psprintf("[%s]", elementType->graphql_name);
		}
		case GRAPHQL_TYPE_JSON:
			return pstrdup("JSON");
		case GRAPHQL_TYPE_ENUM:
		case GRAPHQL_TYPE_COMPOSITE:
		case GRAPHQL_TYPE_RANGE:
			return MakeGraphQLSafeName(schema->mcxt, pgName);
		case GRAPHQL_TYPE_SCALAR:
		case GRAPHQL_TYPE_UNKNOWN:
		default:
			break;
	}

	switch (baseTypeId)
	{
		case BOOLOID:
			return pstrdup("Boolean");
		case INT2OID:
		case INT4OID:
			return pstrdup("Int");
		case INT8OID:
			return pstrdup("BigInt");
		case FLOAT4OID:
		case FLOAT8OID:
			return pstrdup("Float");
		case NUMERICOID:
			return pstrdup("Decimal");
		case TEXTOID:
		case VARCHAROID:
		case BPCHAROID:
		case NAMEOID:
			return pstrdup("String");
		case UUIDOID:
			return pstrdup("UUID");
		case DATEOID:
			return pstrdup("Date");
		case TIMEOID:
		case TIMETZOID:
			return pstrdup("Time");
		case TIMESTAMPOID:
		case TIMESTAMPTZOID:
			return pstrdup("DateTime");
		case BYTEAOID:
			return pstrdup("Bytes");
		default:
			return MakeGraphQLSafeName(schema->mcxt, pgName);
	}
}

static char *
BuildGraphQLInputTypeName(GraphQLSchema *schema, Oid typeid, Oid baseTypeId,
						  Oid elementTypeId,
						  GraphQLTypeMappingKind mappingKind,
						  const char *pgName)
{
	return BuildGraphQLTypeName(schema, typeid, baseTypeId, elementTypeId,
								mappingKind, pgName);
}

static void
EnsureBuiltInInputSupport(GraphQLSchema *schema)
{
	static const char *const orderDirectionValues[] = {
		"ASC",
		"DESC",
		"ASC_NULLS_LAST",
		"DESC_NULLS_FIRST"
	};

	EnsureNamedEnumType(schema, "OrderDirection", "OrderDirection",
						orderDirectionValues,
						lengthof(orderDirectionValues));
}

static void
EnsureNamedEnumType(GraphQLSchema *schema,
					const char *graphql_name,
					const char *graphql_input_name,
					const char *const *values,
					int nvalues)
{
	GraphQLNamedTypeInfo *typeInfo;
	int			i;

	foreach_node(GraphQLNamedTypeInfo, typeInfo, schema->named_types)
	{
		if (strcmp(typeInfo->graphql_name, graphql_name) == 0)
			return;
	}

	typeInfo = palloc0(sizeof(GraphQLNamedTypeInfo));
	typeInfo->type_id = InvalidOid;
	typeInfo->base_type_id = InvalidOid;
	typeInfo->element_type_id = InvalidOid;
	typeInfo->typtype = TYPTYPE_ENUM;
	typeInfo->typcategory = TYPCATEGORY_ENUM;
	typeInfo->mapping_kind = GRAPHQL_TYPE_ENUM;
	typeInfo->schema_name = pstrdup("graphql");
	typeInfo->pg_name = pstrdup(graphql_name);
	typeInfo->graphql_name = pstrdup(graphql_name);
	typeInfo->graphql_input_name = pstrdup(graphql_input_name);
	typeInfo->enum_values = NIL;

	for (i = 0; i < nvalues; i++)
	{
		GraphQLEnumValueInfo *valueInfo = palloc0(sizeof(GraphQLEnumValueInfo));

		valueInfo->label = pstrdup(values[i]);
		typeInfo->enum_values = lappend(typeInfo->enum_values, valueInfo);
	}

	schema->named_types = lappend(schema->named_types, typeInfo);
}

static void
BuildInputObjects(GraphQLSchema *schema, GraphQLTypeInfo *typeInfo)
{
	GraphQLInputObjectInfo *filterInput;
	GraphQLInputObjectInfo *insertInput;
	GraphQLInputObjectInfo *updateInput;
	GraphQLInputObjectInfo *orderByInput;
	ListCell   *lc;

	filterInput = palloc0(sizeof(GraphQLInputObjectInfo));
	filterInput->relid = typeInfo->relid;
	filterInput->kind = GRAPHQL_INPUT_FILTER;
	filterInput->graphql_name = pstrdup(typeInfo->filter_input_name);

	insertInput = palloc0(sizeof(GraphQLInputObjectInfo));
	insertInput->relid = typeInfo->relid;
	insertInput->kind = GRAPHQL_INPUT_INSERT;
	insertInput->graphql_name = pstrdup(typeInfo->insert_input_name);

	updateInput = palloc0(sizeof(GraphQLInputObjectInfo));
	updateInput->relid = typeInfo->relid;
	updateInput->kind = GRAPHQL_INPUT_UPDATE;
	updateInput->graphql_name = pstrdup(typeInfo->update_input_name);

	orderByInput = palloc0(sizeof(GraphQLInputObjectInfo));
	orderByInput->relid = typeInfo->relid;
	orderByInput->kind = GRAPHQL_INPUT_ORDER_BY;
	orderByInput->graphql_name = pstrdup(typeInfo->order_by_input_name);

	foreach(lc, typeInfo->columns)
	{
		GraphQLColumnInfo *columnInfo = lfirst(lc);

		if (columnInfo->selectable)
		{
			AddInputObjectField(filterInput, schema->mcxt, columnInfo->attnum,
								columnInfo->graphql_name,
								columnInfo->graphql_input_type_name,
								false,
								columnInfo->mapping_kind == GRAPHQL_TYPE_ARRAY);
			AddInputObjectField(orderByInput, schema->mcxt, columnInfo->attnum,
								columnInfo->graphql_name,
								"OrderDirection",
								false,
								false);
		}
		if (columnInfo->insertable)
			AddInputObjectField(insertInput, schema->mcxt, columnInfo->attnum,
								columnInfo->graphql_name,
								columnInfo->graphql_input_type_name,
								columnInfo->not_null,
								columnInfo->mapping_kind == GRAPHQL_TYPE_ARRAY);
		if (columnInfo->updatable)
			AddInputObjectField(updateInput, schema->mcxt, columnInfo->attnum,
								columnInfo->graphql_name,
								columnInfo->graphql_input_type_name,
								false,
								columnInfo->mapping_kind == GRAPHQL_TYPE_ARRAY);
	}

	schema->input_objects = lappend(schema->input_objects, filterInput);
	schema->input_objects = lappend(schema->input_objects, insertInput);
	schema->input_objects = lappend(schema->input_objects, updateInput);
	schema->input_objects = lappend(schema->input_objects, orderByInput);
}

static void
AddInputObjectField(GraphQLInputObjectInfo *inputObject,
					MemoryContext mcxt,
					AttrNumber attnum,
					const char *field_name,
					const char *graphql_type_name,
					bool not_null,
					bool is_list)
{
	GraphQLInputFieldInfo *fieldInfo;

	fieldInfo = MemoryContextAllocZero(mcxt, sizeof(GraphQLInputFieldInfo));
	fieldInfo->attnum = attnum;
	fieldInfo->field_name = MemoryContextStrdup(mcxt, field_name);
	fieldInfo->graphql_type_name = MemoryContextStrdup(mcxt, graphql_type_name);
	fieldInfo->not_null = not_null;
	fieldInfo->is_list = is_list;
	inputObject->fields = lappend(inputObject->fields, fieldInfo);
}

static void
BuildRelationships(GraphQLSchema *schema)
{
	Relation	constraintRel;
	TableScanDesc scan;
	HeapTuple	tuple;

	constraintRel = table_open(ConstraintRelationId, AccessShareLock);
	scan = table_beginscan_catalog(constraintRel, 0, NULL);

	while (HeapTupleIsValid(tuple = heap_getnext(scan, ForwardScanDirection)))
	{
		Form_pg_constraint conForm = (Form_pg_constraint) GETSTRUCT(tuple);
		GraphQLTypeInfo *sourceType;
		GraphQLTypeInfo *targetType;
		GraphQLRelationshipInfo *outbound;
		GraphQLRelationshipInfo *inbound;
		AttrNumber	conkey[INDEX_MAX_KEYS];
		AttrNumber	confkey[INDEX_MAX_KEYS];
		int			numkeys;
		bool		isUnique;

		if (conForm->contype != CONSTRAINT_FOREIGN)
			continue;

		sourceType = FindTypeByRelid(schema->types, conForm->conrelid);
		targetType = FindTypeByRelid(schema->types, conForm->confrelid);
		if (sourceType == NULL || targetType == NULL)
			continue;

		DeconstructFkConstraintRow(tuple, &numkeys,
								   conkey, confkey,
								   NULL, NULL, NULL,
								   NULL, NULL);
		isUnique = ForeignKeyIsUnique(constraintRel, conForm->conrelid, conkey, numkeys);

		outbound = palloc0(sizeof(GraphQLRelationshipInfo));
		outbound->constraint_id = conForm->oid;
		outbound->source_relid = conForm->conrelid;
		outbound->target_relid = conForm->confrelid;
		outbound->field_name = MakeOutboundRelationshipName(schema->mcxt,
															conForm->oid,
															conForm->confrelid);
		outbound->is_array = false;
		outbound->is_inbound = false;
		outbound->is_one_to_one = isUnique;
		outbound->nkeys = numkeys;
		memcpy(outbound->source_keys, conkey, sizeof(AttrNumber) * numkeys);
		memcpy(outbound->target_keys, confkey, sizeof(AttrNumber) * numkeys);
		sourceType->relationships = lappend(sourceType->relationships, outbound);

		inbound = palloc0(sizeof(GraphQLRelationshipInfo));
		inbound->constraint_id = conForm->oid;
		inbound->source_relid = conForm->confrelid;
		inbound->target_relid = conForm->conrelid;
		inbound->field_name = MakeInboundRelationshipName(schema->mcxt,
														  conForm->conrelid,
														  !isUnique);
		inbound->is_array = !isUnique;
		inbound->is_inbound = true;
		inbound->is_one_to_one = isUnique;
		inbound->nkeys = numkeys;
		memcpy(inbound->source_keys, confkey, sizeof(AttrNumber) * numkeys);
		memcpy(inbound->target_keys, conkey, sizeof(AttrNumber) * numkeys);
		targetType->relationships = lappend(targetType->relationships, inbound);
	}

	table_endscan(scan);
	table_close(constraintRel, AccessShareLock);
}

static GraphQLTypeInfo *
FindTypeByRelid(List *types, Oid relid)
{
	ListCell   *lc;

	foreach(lc, types)
	{
		GraphQLTypeInfo *typeInfo = lfirst(lc);

		if (typeInfo->relid == relid)
			return typeInfo;
	}

	return NULL;
}

static bool
ForeignKeyIsUnique(Relation constraintRel, Oid relid,
				   AttrNumber *conkey, int numkeys)
{
	TupleDesc	constraintDesc = RelationGetDescr(constraintRel);
	TableScanDesc scan;
	HeapTuple	tuple;
	bool		isUnique = false;

	scan = table_beginscan_catalog(constraintRel, 0, NULL);

	while (HeapTupleIsValid(tuple = heap_getnext(scan, ForwardScanDirection)))
	{
		Form_pg_constraint conForm = (Form_pg_constraint) GETSTRUCT(tuple);

		if (conForm->conrelid != relid)
			continue;
		if (conForm->contype != CONSTRAINT_PRIMARY &&
			conForm->contype != CONSTRAINT_UNIQUE)
			continue;
		if (ConstraintKeysMatch(constraintDesc, tuple,
								Anum_pg_constraint_conkey,
								conkey, numkeys))
		{
			isUnique = true;
			break;
		}
	}

	table_endscan(scan);
	return isUnique;
}

static bool
ConstraintKeysMatch(TupleDesc tupleDesc, HeapTuple tuple,
					AttrNumber attributeNumber,
					AttrNumber *expected, int expected_nkeys)
{
	Datum		datum;
	bool		isnull;
	ArrayType  *arr;
	int			nkeys;

	datum = heap_getattr(tuple, attributeNumber, tupleDesc, &isnull);
	if (isnull)
		return false;

	arr = DatumGetArrayTypeP(datum);
	if (ARR_NDIM(arr) != 1 ||
		ARR_HASNULL(arr) ||
		ARR_ELEMTYPE(arr) != INT2OID)
		elog(ERROR, "constraint key is not a 1-D smallint array");

	nkeys = ARR_DIMS(arr)[0];
	if (nkeys != expected_nkeys)
		return false;

	return memcmp(ARR_DATA_PTR(arr), expected,
				  sizeof(AttrNumber) * nkeys) == 0;
}

static char *
MakeOutboundRelationshipName(MemoryContext mcxt, Oid constraintId, Oid targetRelid)
{
	MemoryContext oldcxt;
	const char *targetName;
	const char *constraintName;
	char	   *result;

	oldcxt = MemoryContextSwitchTo(mcxt);
	targetName = get_rel_name(targetRelid);
	constraintName = get_constraint_name(constraintId);

	if (targetName == NULL)
		targetName = "relation";
	if (constraintName == NULL)
		result = pstrdup(targetName);
	else
		result = psprintf("%s_by_%s", targetName, constraintName);
	MemoryContextSwitchTo(oldcxt);

	return result;
}

static char *
MakeInboundRelationshipName(MemoryContext mcxt, Oid sourceRelid, bool isArray)
{
	MemoryContext oldcxt;
	const char *sourceName;
	char	   *result;

	oldcxt = MemoryContextSwitchTo(mcxt);
	sourceName = get_rel_name(sourceRelid);
	if (sourceName == NULL)
		sourceName = "relation";

	if (isArray)
		result = psprintf("%s_collection", sourceName);
	else
		result = pstrdup(sourceName);
	MemoryContextSwitchTo(oldcxt);

	return result;
}

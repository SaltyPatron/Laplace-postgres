/* The Native module owns its SQL namespace boundaries. This registry is
 * installation metadata; primitive and index calls never execute it. */
#include "postgres.h"
#include "fmgr.h"
#include "utils/builtins.h"
#include "pg_core.h"
#include "commands/extension.h"
#include "lib/stringinfo.h"
#include "catalog/pg_proc.h"
#include "catalog/pg_type.h"
#include "utils/syscache.h"
#include "utils/lsyscache.h"
#include "catalog/dependency.h"
#include "catalog/namespace.h"
#include "nodes/parsenodes.h"
#include "parser/parser.h"
#include "parser/parse_func.h"
#include "parser/parse_type.h"
#include "utils/regproc.h"
#include "access/genam.h"
#include "access/htup_details.h"
#include "access/table.h"
#include "access/xact.h"
#include "catalog/pg_depend.h"
#include "catalog/pg_extension.h"
#include "catalog/pg_language_d.h"
#include "nodes/makefuncs.h"
#include "tcop/utility.h"
#include "utils/fmgroids.h"

typedef struct { const char *symbol; bool sql_scope; } FunctionBinding;
#include "laplace_function_bindings.h"
#include "laplace_current_api.h"

/* Only installation DDL reaches the utility dispatcher. Use PostgreSQL's
 * normal permission, dependency and event-trigger checks, never write the
 * catalogs by hand. Retain the declaration for post-command lookup. */
static void apply_declaration(const char *source, RawStmt *raw)
{
    Node *node = raw->stmt;
    if (!(IsA(node, CreateFunctionStmt) || IsA(node, AlterFunctionStmt) ||
          IsA(node, AlterExtensionContentsStmt) ||
          (IsA(node, DefineStmt) && ((DefineStmt *)node)->kind == OBJECT_TYPE)))
        elog(ERROR, "unexpected Laplace installation statement");
    PlannedStmt *stmt = makeNode(PlannedStmt);
    stmt->commandType = CMD_UTILITY;
    stmt->canSetTag = false;
    stmt->utilityStmt = node;
    stmt->stmt_location = raw->stmt_location;
    stmt->stmt_len = raw->stmt_len;
    ProcessUtility(stmt, source, true, PROCESS_UTILITY_QUERY,
                   NULL, NULL, None_Receiver, NULL);
    CommandCounterIncrement();
}

static void apply_install_ddl(const char *source)
{
    List *statements = raw_parser(source, RAW_PARSE_DEFAULT);
    ListCell *cell;
    foreach(cell, statements)
        apply_declaration(source, lfirst_node(RawStmt, cell));
}

static void ensure_mask256_type(const char *module, Oid extension)
{
    Oid ns = lp_pg_schema();
    Oid mask_oid = GetSysCacheOid2(TYPENAMENSP, Anum_pg_type_oid,
                                   CStringGetDatum("mask256"), ObjectIdGetDatum(ns));
    if (OidIsValid(mask_oid) && get_typisdefined(mask_oid))
        return;

    const char *nsp = quote_identifier(get_namespace_name(ns));
    char *literal = quote_literal_cstr(module);
    StringInfoData ddl;
    initStringInfo(&ddl);
    if (!OidIsValid(mask_oid))
        appendStringInfo(&ddl, "CREATE TYPE %s.mask256;\n", nsp);
    appendStringInfo(&ddl,
        "CREATE OR REPLACE FUNCTION %s.mask256_in(cstring) RETURNS %s.mask256 "
        "LANGUAGE c IMMUTABLE STRICT PARALLEL SAFE AS %s, 'mask256_in';\n"
        "CREATE OR REPLACE FUNCTION %s.mask256_out(%s.mask256) RETURNS cstring "
        "LANGUAGE c IMMUTABLE STRICT PARALLEL SAFE AS %s, 'mask256_out';\n"
        "CREATE OR REPLACE FUNCTION %s.mask256_recv(internal) RETURNS %s.mask256 "
        "LANGUAGE c IMMUTABLE STRICT PARALLEL SAFE AS %s, 'mask256_recv';\n"
        "CREATE OR REPLACE FUNCTION %s.mask256_send(%s.mask256) RETURNS bytea "
        "LANGUAGE c IMMUTABLE STRICT PARALLEL SAFE AS %s, 'mask256_send';\n"
        "CREATE TYPE %s.mask256 (INTERNALLENGTH = 32, INPUT = %s.mask256_in, "
        "OUTPUT = %s.mask256_out, RECEIVE = %s.mask256_recv, SEND = %s.mask256_send, "
        "ALIGNMENT = double, STORAGE = plain);\n",
        nsp, nsp, literal,
        nsp, nsp, literal,
        nsp, nsp, literal,
        nsp, nsp, literal,
        nsp, nsp, nsp, nsp, nsp);
    apply_install_ddl(ddl.data);
    pfree(ddl.data);
    pfree(literal);

    mask_oid = GetSysCacheOid2(TYPENAMENSP, Anum_pg_type_oid,
                               CStringGetDatum("mask256"), ObjectIdGetDatum(ns));
    if (OidIsValid(mask_oid) && getExtensionOfObject(TypeRelationId, mask_oid) != extension) {
        char *add_type = psprintf("ALTER EXTENSION laplace ADD TYPE %s.mask256", nsp);
        apply_install_ddl(add_type);
        pfree(add_type);
    }

    const struct { const char *name; Oid arg; } io_fns[4] = {
        { "mask256_in",   CSTRINGOID },
        { "mask256_out",  mask_oid   },
        { "mask256_recv", INTERNALOID },
        { "mask256_send", mask_oid   }
    };
    char *raw_ns = get_namespace_name(ns);
    for (int i = 0; i < 4; i++) {
        Oid arg = io_fns[i].arg;
        Oid fn = LookupFuncName(list_make2(makeString(raw_ns), makeString((char *)io_fns[i].name)), 1, &arg, true);
        if (OidIsValid(fn) && getExtensionOfObject(ProcedureRelationId, fn) != extension) {
            char *add_fn = psprintf("ALTER EXTENSION laplace ADD FUNCTION %s", format_procedure_qualified(fn));
            apply_install_ddl(add_fn);
            pfree(add_fn);
        }
    }
}

/* Native declarations are shared by cold install, version transition and
 * missing-object repair. PostgreSQL parses the signature; no name guessing,
 * body scraping, caller search_path or foreign-object adoption is involved. */
static void restore_declared_api(const char *module,Oid extension)
{
    ensure_mask256_type(module,extension);
    char *bound=lp_pg_sql(current_api),*literal=quote_literal_cstr(module);
    const char *at=bound,*tag="'MODULE_PATHNAME'",*next;
    StringInfoData sql;initStringInfo(&sql);
    while((next=strstr(at,tag))!=NULL){
        appendBinaryStringInfo(&sql,at,(int)(next-at));appendStringInfoString(&sql,literal);at=next+strlen(tag);
    }
    appendStringInfoString(&sql,at);
    List *declarations=raw_parser(sql.data,RAW_PARSE_DEFAULT);
    ListCell *raw_cell;
    foreach(raw_cell,declarations){
        RawStmt *raw=lfirst_node(RawStmt,raw_cell);
        /* Install and update already apply the API's function comments.
         * They do not declare a binding. Never execute arbitrary statements
         * while repairing a missing function. */
        if(IsA(raw->stmt,CommentStmt) && ((CommentStmt *)raw->stmt)->objtype==OBJECT_FUNCTION)continue;
        if(!IsA(raw->stmt,CreateFunctionStmt))elog(ERROR,"Native API declaration is not a function");
        CreateFunctionStmt *function=(CreateFunctionStmt *)raw->stmt;
        if(list_length(function->funcname)!=2 ||
           get_namespace_oid(strVal(linitial(function->funcname)),false)!=lp_pg_schema())
            elog(ERROR,"Native API declaration is outside its installed namespace");
        Oid arguments[FUNC_MAX_ARGS];int count=0;
        ListCell *arg_cell;
        foreach(arg_cell,function->parameters){
            FunctionParameter *argument=lfirst_node(FunctionParameter,arg_cell);
            if(argument->mode==FUNC_PARAM_OUT || argument->mode==FUNC_PARAM_TABLE)continue;
            if(count==FUNC_MAX_ARGS)elog(ERROR,"Native API declaration has too many arguments");
            arguments[count++]=LookupTypeNameOid(NULL,argument->argType,false);
        }
        Oid procedure=LookupFuncName(function->funcname,count,arguments,true);
        if(OidIsValid(procedure)){
            if(getExtensionOfObject(ProcedureRelationId,procedure)!=extension)
                ereport(ERROR,(errcode(ERRCODE_DUPLICATE_OBJECT),errmsg("Native API conflicts with a foreign function: %s",format_procedure_qualified(procedure))));
            if(!function->replace)continue;
        }
        apply_declaration(sql.data, raw);
        procedure=LookupFuncName(function->funcname,count,arguments,false);
        if(getExtensionOfObject(ProcedureRelationId,procedure)!=extension){
            char *membership=psprintf("ALTER EXTENSION laplace ADD %s %s",
                function->is_procedure?"PROCEDURE":"FUNCTION",format_procedure_qualified(procedure));
            apply_install_ddl(membership);
            pfree(membership);
        }
    }
    pfree(bound);pfree(literal);pfree(sql.data);
}

PG_FUNCTION_INFO_V1(laplace_function_bindings);
Datum laplace_function_bindings(PG_FUNCTION_ARGS)
{
    TupleDesc descriptor;
    Tuplestorestate *rows=set_begin(fcinfo,"laplace_function_bindings",&descriptor);
    bool nulls[2]={false,false};
    for(size_t i=0;i<lengthof(bindings);i++){
        Datum values[2]={CStringGetTextDatum(bindings[i].symbol),BoolGetDatum(bindings[i].sql_scope)};
        set_put(fcinfo,rows,descriptor,values,nulls);
    }
    PG_RETURN_NULL();
}

/* Keep the scan and the DDL phases separate. CREATE OR REPLACE can
 * invalidate pg_proc cache entries and change the dependency list. */
static List *member_routines(Oid extension)
{
    Relation deps = table_open(DependRelationId, AccessShareLock);
    ScanKeyData keys[2];
    ScanKeyInit(&keys[0], Anum_pg_depend_refclassid, BTEqualStrategyNumber,
                F_OIDEQ, ObjectIdGetDatum(ExtensionRelationId));
    ScanKeyInit(&keys[1], Anum_pg_depend_refobjid, BTEqualStrategyNumber,
                F_OIDEQ, ObjectIdGetDatum(extension));
    SysScanDesc scan = systable_beginscan(deps, DependReferenceIndexId, true, NULL, 2, keys);
    List *members = NIL;
    HeapTuple tuple;
    while (HeapTupleIsValid(tuple = systable_getnext(scan))) {
        Form_pg_depend dep = (Form_pg_depend)GETSTRUCT(tuple);
        if (dep->classid == ProcedureRelationId && dep->deptype == DEPENDENCY_EXTENSION)
            members = lappend_oid(members, dep->objid);
    }
    systable_endscan(scan);
    table_close(deps, AccessShareLock);
    return members;
}

static bool has_search_path(HeapTuple proc)
{
    bool missing;
    Datum value = SysCacheGetAttr(PROCOID, proc, Anum_pg_proc_proconfig, &missing);
    if (missing) return false;
    ArrayType *config = DatumGetArrayTypeP(value);
    ArrayIterator iter = array_create_iterator(config, 0, NULL);
    bool found = false;
    while (array_iterate(iter, &value, &missing)) {
        if (missing) continue;
        char *option = TextDatumGetCString(value);
        found = strncmp(option, "search_path=", sizeof("search_path=") - 1) == 0;
        pfree(option);
        if (found) break;
    }
    array_free_iterator(iter);
    return found;
}

static HeapTuple routine_tuple(Oid oid)
{
    HeapTuple tuple = SearchSysCache1(PROCOID, ObjectIdGetDatum(oid));
    if (!HeapTupleIsValid(tuple))
        ereport(ERROR, (errcode(ERRCODE_UNDEFINED_FUNCTION),
                        errmsg("Laplace function binding: routine %u disappeared", oid)));
    return tuple;
}

/* Change just the parsed AS clause of the installed definition, preserving
 * overloads, defaults, privileges, dependencies and the function's OID. */
static void rebind_module(Oid oid, const char *module, const char *symbol)
{
    char *source = TextDatumGetCString(OidFunctionCall1(F_PG_GET_FUNCTIONDEF, ObjectIdGetDatum(oid)));
    List *stmts = raw_parser(source, RAW_PARSE_DEFAULT);
    if (list_length(stmts) != 1)
        elog(ERROR, "unexpected Laplace definition for routine %u", oid);
    RawStmt *raw = linitial_node(RawStmt, stmts);
    CreateFunctionStmt *fn = castNode(CreateFunctionStmt, raw->stmt);
    ListCell *cell;
    foreach(cell, fn->options) {
        DefElem *option = lfirst_node(DefElem, cell);
        if (strcmp(option->defname, "as") != 0) continue;
        option->arg = (Node *)list_make2(makeString(pstrdup(module)), makeString(pstrdup(symbol)));
        apply_declaration(source, raw);
        return;
    }
    ereport(ERROR, (errmsg("Laplace function binding: missing C body for %s",
                           format_procedure_qualified(oid))));
}

PG_FUNCTION_INFO_V1(laplace_restore_function_bindings);
Datum laplace_restore_function_bindings(PG_FUNCTION_ARGS)
{
    HeapTuple self = routine_tuple(fcinfo->flinfo->fn_oid);
    char *module = TextDatumGetCString(SysCacheGetAttrNotNull(PROCOID, self, Anum_pg_proc_probin));
    ReleaseSysCache(self);
    Oid extension = get_extension_oid("laplace", false);
    restore_declared_api(module, extension);
    List *members = member_routines(extension);
    bool present[lengthof(bindings)] = {false};
    ListCell *cell;
    foreach(cell, members) {
        CHECK_FOR_INTERRUPTS();
        Oid oid = lfirst_oid(cell);
        HeapTuple tuple = routine_tuple(oid);
        Form_pg_proc proc = (Form_pg_proc)GETSTRUCT(tuple);
        bool native = proc->prolang == ClanguageId;
        bool reset = (native || (proc->prolang == SQLlanguageId && !proc->prosecdef))
                     && has_search_path(tuple);
        char *symbol = NULL;
        if (native) {
            bool missing;
            Datum value = SysCacheGetAttr(PROCOID, tuple, Anum_pg_proc_probin, &missing);
            char *library = missing ? NULL : TextDatumGetCString(value);
            char *name = TextDatumGetCString(SysCacheGetAttrNotNull(PROCOID, tuple, Anum_pg_proc_prosrc));
            size_t i = 0;
            while (i < lengthof(bindings) && strcmp(bindings[i].symbol, name) != 0) i++;
            if (i == lengthof(bindings))
                ereport(ERROR, (errmsg("Native function has no binding contract: %s",
                                       format_procedure_qualified(oid))));
            present[i] = true;
            if (!library || strcmp(library, module) != 0)
                symbol = name;
        }
        ReleaseSysCache(tuple);
        if (symbol) rebind_module(oid, module, symbol);
        if (reset) {
            char *reset_sql = psprintf("ALTER ROUTINE %s RESET search_path", format_procedure_qualified(oid));
            apply_install_ddl(reset_sql);
            pfree(reset_sql);
        }
    }
    for (size_t i = 0; i < lengthof(bindings); i++)
        if (!present[i])
            ereport(ERROR, (errcode(ERRCODE_UNDEFINED_FUNCTION),
                            errmsg("Native API is missing its declared function: %s", bindings[i].symbol)));
    PG_RETURN_VOID();
}

/* SPDX-License-Identifier: Apache-2.0 */
/* ADBC 1.0/1.1 behavior of the statically linked driver, exercised from C11. */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "quixote/adbc.h"

#define CHECK(cond)                                                       \
  do {                                                                    \
    if (!(cond)) {                                                        \
      fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #cond); \
      exit(1);                                                            \
    }                                                                     \
  } while (0)

#define OK(call)                                                          \
  do {                                                                    \
    struct AdbcError ok_error = ADBC_ERROR_INIT;                          \
    AdbcStatusCode ok_status = (call);                                    \
    if (ok_status != ADBC_STATUS_OK) {                                    \
      fprintf(stderr, "%s:%d: %s -> %d: %s\n", __FILE__, __LINE__, #call, \
              (int)ok_status, ok_error.message ? ok_error.message : "");  \
      exit(1);                                                            \
    }                                                                     \
    if (ok_error.release) ok_error.release(&ok_error);                    \
  } while (0)

static struct AdbcDriver driver;

/* --- Minimal Arrow producers for bound parameters and ingest ---------------- */

struct Owned {
  int64_t values[8];
  const void* buffers[2];
  struct ArrowArray child;
  struct ArrowArray* children[1];
  struct ArrowSchema child_schema;
  struct ArrowSchema* child_schemas[1];
};

static void ReleaseArray(struct ArrowArray* array) {
  if (array->private_data) free(array->private_data);
  array->private_data = NULL;
  array->release = NULL;
}
static void ReleaseChildArray(struct ArrowArray* array) { array->release = NULL; }
static void ReleaseSchema(struct ArrowSchema* schema) {
  if (schema->private_data) free(schema->private_data);
  schema->private_data = NULL;
  schema->release = NULL;
}
static void ReleaseChildSchema(struct ArrowSchema* schema) { schema->release = NULL; }

/* One non-null int64 column named `name`, as a struct batch. */
static void MakeInt64Batch(const char* name, const int64_t* values, int64_t length, struct ArrowSchema* schema,
                           struct ArrowArray* array) {
  struct Owned* owned = calloc(1, sizeof(struct Owned));
  struct Owned* schema_owned = calloc(1, sizeof(struct Owned));
  CHECK(owned && schema_owned && length <= 8);
  memcpy(owned->values, values, (size_t)length * sizeof(int64_t));
  owned->buffers[0] = NULL;
  owned->buffers[1] = owned->values;
  owned->child = (struct ArrowArray){length, 0, 0, 2, 0, owned->buffers, NULL, NULL, ReleaseChildArray, NULL};
  owned->children[0] = &owned->child;
  static const void* struct_buffers[1] = {NULL};
  *array = (struct ArrowArray){length, 0, 0, 1, 1, struct_buffers, owned->children, NULL, ReleaseArray, owned};
  schema_owned->child_schema = (struct ArrowSchema){"l", name, NULL, 0, 0, NULL, NULL, ReleaseChildSchema, NULL};
  schema_owned->child_schemas[0] = &schema_owned->child_schema;
  *schema = (struct ArrowSchema){"+s", "", NULL, 0, 1, schema_owned->child_schemas, NULL, ReleaseSchema, schema_owned};
}

/* --- Result helpers ------------------------------------------------------ */

/* Sums column 0 (int64) over the stream and returns the row count. */
static int64_t ReadInt64Sum(struct ArrowArrayStream* stream, int64_t* sum) {
  struct ArrowSchema schema;
  CHECK(stream->get_schema(stream, &schema) == 0);
  CHECK(schema.n_children >= 1);
  CHECK(strcmp(schema.children[0]->format, "l") == 0);
  schema.release(&schema);
  int64_t rows = 0;
  *sum = 0;
  for (;;) {
    struct ArrowArray array;
    CHECK(stream->get_next(stream, &array) == 0);
    if (!array.release) break;
    const struct ArrowArray* column = array.children[0];
    const int64_t* values = (const int64_t*)column->buffers[1];
    for (int64_t i = 0; i < array.length; ++i) *sum += values[column->offset + i];
    rows += array.length;
    array.release(&array);
  }
  stream->release(stream);
  return rows;
}

static int64_t QueryInt64Sum(struct AdbcConnection* conn, const char* sql, int64_t* sum) {
  struct AdbcStatement stmt = {0};
  OK(driver.StatementNew(conn, &stmt, &ok_error));
  OK(driver.StatementSetSqlQuery(&stmt, sql, &ok_error));
  struct ArrowArrayStream stream;
  int64_t affected = 0;
  OK(driver.StatementExecuteQuery(&stmt, &stream, &affected, &ok_error));
  const int64_t rows = ReadInt64Sum(&stream, sum);
  OK(driver.StatementRelease(&stmt, &ok_error));
  return rows;
}

static AdbcStatusCode Update(struct AdbcConnection* conn, const char* sql, int64_t* affected) {
  struct AdbcStatement stmt = {0};
  struct AdbcError error = ADBC_ERROR_INIT;
  OK(driver.StatementNew(conn, &stmt, &ok_error));
  OK(driver.StatementSetSqlQuery(&stmt, sql, &ok_error));
  const AdbcStatusCode status = driver.StatementExecuteQuery(&stmt, NULL, affected, &error);
  if (error.release) error.release(&error);
  OK(driver.StatementRelease(&stmt, &ok_error));
  return status;
}

static int64_t StreamRows(struct ArrowArrayStream* stream) {
  int64_t rows = 0;
  for (;;) {
    struct ArrowArray array;
    CHECK(stream->get_next(stream, &array) == 0);
    if (!array.release) break;
    rows += array.length;
    array.release(&array);
  }
  stream->release(stream);
  return rows;
}

/* --- Tests --------------------------------------------------------------- */

static void VersionNegotiation(void) {
  unsigned char raw[sizeof(struct AdbcDriver)];
  memset(raw, 0xAB, sizeof(raw));
  OK(QuixoteAdbcDriverInit(ADBC_VERSION_1_0_0, raw, &ok_error));
  for (size_t i = ADBC_DRIVER_1_0_0_SIZE; i < sizeof(raw); ++i) CHECK(raw[i] == 0xAB);
  struct AdbcDriver* v10 = (struct AdbcDriver*)raw;
  CHECK(v10->DatabaseNew && v10->StatementExecuteQuery && v10->release);

  struct AdbcError error = ADBC_ERROR_INIT;
  CHECK(QuixoteAdbcDriverInit(2000000, &driver, &error) == ADBC_STATUS_NOT_IMPLEMENTED);
  CHECK(error.message && error.release);
  error.release(&error);
  CHECK(QuixoteAdbcDriverInit(2000000, &driver, NULL) == ADBC_STATUS_NOT_IMPLEMENTED);

  memset(&driver, 0, sizeof(driver));
  OK(QuixoteAdbcDriverInit(ADBC_VERSION_1_1_0, &driver, &ok_error));
  CHECK(driver.StatementCancel && driver.ErrorFromArrayStream && driver.ConnectionGetOption);
}

/* A 1.0 caller's AdbcError has no private fields; vendor_code 0 must keep them untouched. */
static void LegacyErrorLeavesPrivateFields(struct AdbcConnection* conn) {
  struct AdbcStatement stmt = {0};
  OK(driver.StatementNew(conn, &stmt, &ok_error));
  struct AdbcError error;
  memset(&error, 0, sizeof(error));
  error.private_data = (void*)0x1;
  error.private_driver = (struct AdbcDriver*)0x2;
  CHECK(driver.StatementExecuteQuery(&stmt, NULL, NULL, &error) == ADBC_STATUS_INVALID_STATE);
  CHECK(error.private_data == (void*)0x1 && error.private_driver == (struct AdbcDriver*)0x2);
  CHECK(error.message && error.release && error.vendor_code == 0);
  error.release(&error);
  CHECK(driver.StatementExecuteQuery(&stmt, NULL, NULL, NULL) == ADBC_STATUS_INVALID_STATE);
  OK(driver.StatementRelease(&stmt, &ok_error));
}

static void QueriesDdlAndParameters(struct AdbcConnection* conn) {
  int64_t sum = 0;
  CHECK(QueryInt64Sum(conn, "SELECT x * 2 AS y FROM (VALUES (1), (2), (3)) t(x)", &sum) == 3);
  CHECK(sum == 12);

  int64_t affected = -7;
  CHECK(Update(conn, "CREATE TABLE base AS SELECT x FROM (VALUES (1), (2), (3)) t(x)", &affected) == ADBC_STATUS_OK);
  CHECK(affected == 3);
  /* With a result stream, a statement without rows returns its Count, as DuckDB does. */
  CHECK(QueryInt64Sum(conn, "CREATE TABLE counted AS SELECT x FROM base WHERE x > 1", &sum) == 1 && sum == 2);
  CHECK(Update(conn, "SELECT (", &affected) == ADBC_STATUS_INVALID_ARGUMENT);
  CHECK(Update(conn, "SELECT * FROM missing", &affected) == ADBC_STATUS_INVALID_ARGUMENT);

  /* Bound parameter: one row. */
  struct AdbcStatement stmt = {0};
  OK(driver.StatementNew(conn, &stmt, &ok_error));
  OK(driver.StatementSetSqlQuery(&stmt, "SELECT x FROM base WHERE x >= ?", &ok_error));
  OK(driver.StatementPrepare(&stmt, &ok_error));
  struct ArrowSchema param_schema;
  OK(driver.StatementGetParameterSchema(&stmt, &param_schema, &ok_error));
  CHECK(param_schema.n_children == 1);
  param_schema.release(&param_schema);
  const int64_t two = 2;
  struct ArrowSchema schema;
  struct ArrowArray array;
  MakeInt64Batch("p", &two, 1, &schema, &array);
  OK(driver.StatementBind(&stmt, &array, &schema, &ok_error));
  CHECK(!array.release && !schema.release);
  struct ArrowArrayStream stream;
  OK(driver.StatementExecuteQuery(&stmt, &stream, NULL, &ok_error));
  CHECK(ReadInt64Sum(&stream, &sum) == 2 && sum == 5);
  OK(driver.StatementRelease(&stmt, &ok_error));

  /* Missing parameters are reported. */
  OK(driver.StatementNew(conn, &stmt, &ok_error));
  OK(driver.StatementSetSqlQuery(&stmt, "SELECT ? AS v", &ok_error));
  struct AdbcError error = ADBC_ERROR_INIT;
  CHECK(driver.StatementExecuteQuery(&stmt, &stream, NULL, &error) == ADBC_STATUS_INVALID_STATE);
  error.release(&error);
  OK(driver.StatementRelease(&stmt, &ok_error));
}

static AdbcStatusCode IngestRows(struct AdbcConnection* conn, const char* table, const char* mode,
                                 const int64_t* values, int64_t length, int64_t* affected) {
  struct AdbcStatement stmt = {0};
  OK(driver.StatementNew(conn, &stmt, &ok_error));
  OK(driver.StatementSetOption(&stmt, ADBC_INGEST_OPTION_TARGET_TABLE, table, &ok_error));
  OK(driver.StatementSetOption(&stmt, ADBC_INGEST_OPTION_MODE, mode, &ok_error));
  struct ArrowSchema schema;
  struct ArrowArray array;
  MakeInt64Batch("v", values, length, &schema, &array);
  OK(driver.StatementBind(&stmt, &array, &schema, &ok_error));
  struct AdbcError error = ADBC_ERROR_INIT;
  const AdbcStatusCode status = driver.StatementExecuteQuery(&stmt, NULL, affected, &error);
  if (error.release) error.release(&error);
  OK(driver.StatementRelease(&stmt, &ok_error));
  return status;
}

static void BulkIngest(struct AdbcConnection* conn) {
  const int64_t first[3] = {1, 2, 3};
  const int64_t second[2] = {10, 20};
  int64_t affected = 0;
  CHECK(IngestRows(conn, "ingested", ADBC_INGEST_OPTION_MODE_CREATE, first, 3, &affected) == ADBC_STATUS_OK);
  CHECK(affected == 3);
  CHECK(IngestRows(conn, "ingested", ADBC_INGEST_OPTION_MODE_CREATE, first, 3, &affected) ==
        ADBC_STATUS_ALREADY_EXISTS);
  CHECK(IngestRows(conn, "ingested", ADBC_INGEST_OPTION_MODE_APPEND, second, 2, &affected) == ADBC_STATUS_OK);
  CHECK(IngestRows(conn, "absent", ADBC_INGEST_OPTION_MODE_APPEND, second, 2, &affected) == ADBC_STATUS_NOT_FOUND);
  int64_t sum = 0;
  CHECK(QueryInt64Sum(conn, "SELECT v FROM ingested", &sum) == 5 && sum == 36);
  CHECK(IngestRows(conn, "ingested", ADBC_INGEST_OPTION_MODE_REPLACE, second, 2, &affected) == ADBC_STATUS_OK);
  CHECK(QueryInt64Sum(conn, "SELECT v FROM ingested", &sum) == 2 && sum == 30);
}

static void Metadata(struct AdbcConnection* conn) {
  struct ArrowArrayStream stream;
  OK(driver.ConnectionGetInfo(conn, NULL, 0, &stream, &ok_error));
  CHECK(StreamRows(&stream) >= 5);
  const uint32_t codes[2] = {ADBC_INFO_VENDOR_NAME, 999999};
  OK(driver.ConnectionGetInfo(conn, codes, 2, &stream, &ok_error));
  CHECK(StreamRows(&stream) == 1);
  OK(driver.ConnectionGetInfo(conn, codes, 0, &stream, &ok_error));
  CHECK(StreamRows(&stream) == 0);

  OK(driver.ConnectionGetTableTypes(conn, &stream, &ok_error));
  CHECK(StreamRows(&stream) == 2);

  OK(driver.ConnectionGetObjects(conn, ADBC_OBJECT_DEPTH_ALL, NULL, NULL, NULL, NULL, NULL, &stream, &ok_error));
  struct ArrowSchema schema;
  CHECK(stream.get_schema(&stream, &schema) == 0);
  CHECK(schema.n_children == 2 && strcmp(schema.children[0]->name, "catalog_name") == 0);
  schema.release(&schema);
  CHECK(StreamRows(&stream) == 1);

  /* Truncated depths return the parents with a null child list. */
  OK(driver.ConnectionGetObjects(conn, ADBC_OBJECT_DEPTH_CATALOGS, NULL, NULL, NULL, NULL, NULL, &stream, &ok_error));
  {
    struct ArrowArray array;
    CHECK(stream.get_next(&stream, &array) == 0 && array.length == 1);
    const struct ArrowArray* schemas = array.children[1];
    const uint8_t* validity = (const uint8_t*)schemas->buffers[0];
    CHECK(schemas->null_count == 1 || (validity && !(validity[0] & 1)));
    array.release(&array);
    stream.release(&stream);
  }
  OK(driver.ConnectionGetObjects(conn, ADBC_OBJECT_DEPTH_TABLES, NULL, NULL, "bas%", NULL, NULL, &stream, &ok_error));
  CHECK(StreamRows(&stream) == 1);
  struct AdbcError depth_error = ADBC_ERROR_INIT;
  CHECK(driver.ConnectionGetObjects(conn, 7, NULL, NULL, NULL, NULL, NULL, &stream, &depth_error) ==
        ADBC_STATUS_INVALID_ARGUMENT);
  depth_error.release(&depth_error);

  OK(driver.ConnectionGetTableSchema(conn, NULL, NULL, "base", &schema, &ok_error));
  CHECK(schema.n_children == 1 && strcmp(schema.children[0]->name, "x") == 0);
  schema.release(&schema);
  struct AdbcError error = ADBC_ERROR_INIT;
  CHECK(driver.ConnectionGetTableSchema(conn, NULL, NULL, "absent", &schema, &error) == ADBC_STATUS_NOT_FOUND);
  error.release(&error);
}

static void ReExecuteInvalidatesOnlyTheOldStream(struct AdbcConnection* conn) {
  struct AdbcStatement stmt = {0};
  OK(driver.StatementNew(conn, &stmt, &ok_error));
  OK(driver.StatementSetSqlQuery(&stmt, "SELECT x FROM base", &ok_error));
  struct ArrowArrayStream first, second;
  OK(driver.StatementExecuteQuery(&stmt, &first, NULL, &ok_error));
  OK(driver.StatementExecuteQuery(&stmt, &second, NULL, &ok_error));
  struct ArrowArray array;
  CHECK(first.get_next(&first, &array) == ECANCELED);
  AdbcStatusCode status = ADBC_STATUS_OK;
  const struct AdbcError* detail = driver.ErrorFromArrayStream(&first, &status);
  CHECK(detail && detail->message && status == ADBC_STATUS_CANCELLED);
  first.release(&first);
  int64_t sum = 0;
  CHECK(ReadInt64Sum(&second, &sum) == 3 && sum == 6);
  /* With nothing left to cancel, cancel reports INVALID_STATE (adbc.h). */
  struct AdbcError cancel_error = ADBC_ERROR_INIT;
  CHECK(driver.StatementCancel(&stmt, &cancel_error) == ADBC_STATUS_INVALID_STATE);
  cancel_error.release(&cancel_error);
  CHECK(driver.ConnectionCancel(conn, &cancel_error) == ADBC_STATUS_INVALID_STATE);
  cancel_error.release(&cancel_error);
  OK(driver.StatementRelease(&stmt, &ok_error));
}

/* Cancelling one statement leaves another statement's stream running. */
static void CancelIsOwnedByOneStatement(struct AdbcConnection* conn) {
  struct AdbcStatement a = {0}, b = {0};
  OK(driver.StatementNew(conn, &a, &ok_error));
  OK(driver.StatementNew(conn, &b, &ok_error));
  OK(driver.StatementSetSqlQuery(&a, "SELECT x FROM base", &ok_error));
  OK(driver.StatementSetSqlQuery(&b, "SELECT x FROM base", &ok_error));
  struct ArrowArrayStream sa, sb;
  OK(driver.StatementExecuteQuery(&a, &sa, NULL, &ok_error));
  OK(driver.StatementExecuteQuery(&b, &sb, NULL, &ok_error));
  OK(driver.StatementCancel(&b, &ok_error));
  struct ArrowArray array;
  CHECK(sb.get_next(&sb, &array) == ECANCELED);
  sb.release(&sb);
  int64_t sum = 0;
  CHECK(ReadInt64Sum(&sa, &sum) == 3 && sum == 6);
  OK(driver.StatementRelease(&a, &ok_error));
  OK(driver.StatementRelease(&b, &ok_error));
}

/* A producer that cancels the binding statement from inside get_next. */
static struct AdbcStatement* cancel_target;
static int cancel_calls;
static int CancellingSchema(struct ArrowArrayStream* s, struct ArrowSchema* out) {
  (void)s;
  struct ArrowArray array;
  const int64_t one = 1;
  MakeInt64Batch("v", &one, 1, out, &array);
  array.release(&array);
  return 0;
}
static int CancellingNext(struct ArrowArrayStream* s, struct ArrowArray* out) {
  (void)s;
  if (cancel_calls++ > 0) {
    out->release = NULL;
    return 0;
  }
  struct AdbcError error = ADBC_ERROR_INIT;
  CHECK(driver.StatementCancel(cancel_target, &error) == ADBC_STATUS_OK);
  struct ArrowSchema schema;
  const int64_t one = 1;
  MakeInt64Batch("v", &one, 1, &schema, out);
  schema.release(&schema);
  return 0;
}
static const char* CancellingError(struct ArrowArrayStream* s) { (void)s; return NULL; }
static void CancellingRelease(struct ArrowArrayStream* s) { s->release = NULL; }

static void BindingAndIngestRules(struct AdbcConnection* conn) {
  struct AdbcStatement stmt = {0};
  struct AdbcError error = ADBC_ERROR_INIT;
  struct ArrowSchema schema;
  struct ArrowArray array;
  struct ArrowArrayStream stream;
  int64_t affected = -1, sum = 0;

  /* A cancel during BindStream stops the ingest before it publishes anything. */
  OK(driver.StatementNew(conn, &stmt, &ok_error));
  OK(driver.StatementSetOption(&stmt, ADBC_INGEST_OPTION_TARGET_TABLE, "never", &ok_error));
  cancel_target = &stmt;
  struct ArrowArrayStream producer = {CancellingSchema, CancellingNext, CancellingError, CancellingRelease, NULL};
  CHECK(driver.StatementBindStream(&stmt, &producer, &error) == ADBC_STATUS_CANCELLED);
  error.release(&error);
  CHECK(driver.StatementExecuteQuery(&stmt, NULL, &affected, &error) == ADBC_STATUS_INVALID_STATE);
  error.release(&error);
  OK(driver.StatementRelease(&stmt, &ok_error));

  /* Ingest into schema temp lands where SQL reads temp. */
  OK(driver.StatementNew(conn, &stmt, &ok_error));
  OK(driver.StatementSetOption(&stmt, ADBC_INGEST_OPTION_TARGET_TABLE, "hidden", &ok_error));
  OK(driver.StatementSetOption(&stmt, ADBC_INGEST_OPTION_TARGET_DB_SCHEMA, "temp", &ok_error));
  const int64_t seven = 7;
  MakeInt64Batch("v", &seven, 1, &schema, &array);
  OK(driver.StatementBind(&stmt, &array, &schema, &ok_error));
  OK(driver.StatementExecuteQuery(&stmt, NULL, &affected, &ok_error));
  CHECK(affected == 1);
  OK(driver.StatementRelease(&stmt, &ok_error));
  CHECK(QueryInt64Sum(conn, "SELECT v FROM temp.hidden", &sum) == 1 && sum == 7);

  /* A result set takes at most one row of bound values, and new SQL drops old bindings. */
  OK(driver.StatementNew(conn, &stmt, &ok_error));
  OK(driver.StatementSetSqlQuery(&stmt, "SELECT ? AS v", &ok_error));
  const int64_t pair[2] = {45, 70};
  MakeInt64Batch("p", pair, 2, &schema, &array);
  OK(driver.StatementBind(&stmt, &array, &schema, &ok_error));
  CHECK(driver.StatementExecuteQuery(&stmt, &stream, NULL, &error) == ADBC_STATUS_NOT_IMPLEMENTED);
  error.release(&error);
  OK(driver.StatementSetSqlQuery(&stmt, "SELECT x FROM base", &ok_error));
  OK(driver.StatementExecuteQuery(&stmt, &stream, NULL, &ok_error));
  CHECK(ReadInt64Sum(&stream, &sum) == 3);

  /* Zero bound rows run nothing. */
  OK(driver.StatementSetSqlQuery(&stmt, "CREATE TABLE zero_rows AS SELECT CAST(? AS BIGINT) AS v", &ok_error));
  MakeInt64Batch("p", pair, 0, &schema, &array);
  OK(driver.StatementBind(&stmt, &array, &schema, &ok_error));
  OK(driver.StatementExecuteQuery(&stmt, NULL, &affected, &ok_error));
  CHECK(affected == 0);
  OK(driver.StatementRelease(&stmt, &ok_error));
  CHECK(Update(conn, "SELECT * FROM zero_rows", &affected) == ADBC_STATUS_INVALID_ARGUMENT);

  /* Parameterized scripts are rejected before any statement runs. */
  OK(driver.StatementNew(conn, &stmt, &ok_error));
  OK(driver.StatementSetSqlQuery(&stmt, "CREATE TABLE script_t AS SELECT ? AS x; SELECT x FROM script_t", &ok_error));
  CHECK(driver.StatementPrepare(&stmt, &error) == ADBC_STATUS_NOT_IMPLEMENTED);
  error.release(&error);
  OK(driver.StatementRelease(&stmt, &ok_error));
}

static void ReleaseOrder(struct AdbcDatabase* db, struct AdbcConnection* conn) {
  struct AdbcStatement stmt = {0};
  OK(driver.StatementNew(conn, &stmt, &ok_error));
  struct AdbcError error = ADBC_ERROR_INIT;
  CHECK(driver.ConnectionRelease(conn, &error) == ADBC_STATUS_INVALID_STATE);
  error.release(&error);
  OK(driver.StatementRelease(&stmt, &ok_error));
  CHECK(driver.DatabaseRelease(db, &error) == ADBC_STATUS_INVALID_STATE);
  error.release(&error);
}

static void SharedDatabaseCatalog(struct AdbcDatabase* db) {
  struct AdbcConnection other = {0};
  OK(driver.ConnectionNew(&other, &ok_error));
  OK(driver.ConnectionInit(&other, db, &ok_error));
  int64_t sum = 0;
  CHECK(QueryInt64Sum(&other, "SELECT v FROM ingested", &sum) == 2 && sum == 30);
  OK(driver.ConnectionRelease(&other, &ok_error));
}

int main(void) {
  VersionNegotiation();
  /* Driver managers pass the whole URI when the scheme selects the driver. */
  {
    const char* accepted[] = {"quixote://", "quixote:", "quixote://:memory:", ":memory:", ""};
    for (size_t i = 0; i < sizeof(accepted) / sizeof(accepted[0]); ++i) {
      struct AdbcDatabase probe = {0};
      OK(driver.DatabaseNew(&probe, &ok_error));
      OK(driver.DatabaseSetOption(&probe, "uri", accepted[i], &ok_error));
      OK(driver.DatabaseRelease(&probe, &ok_error));
    }
    struct AdbcDatabase probe = {0};
    struct AdbcError uri_error = ADBC_ERROR_INIT;
    OK(driver.DatabaseNew(&probe, &ok_error));
    CHECK(driver.DatabaseSetOption(&probe, "uri", "quixote://somewhere", &uri_error) == ADBC_STATUS_INVALID_ARGUMENT);
    uri_error.release(&uri_error);
    OK(driver.DatabaseRelease(&probe, &ok_error));
  }
  struct AdbcDatabase db = {0};
  OK(driver.DatabaseNew(&db, &ok_error));
  OK(driver.DatabaseSetOption(&db, "quixote.cpu_threads", "2", &ok_error));
  struct AdbcError error = ADBC_ERROR_INIT;
  CHECK(driver.DatabaseSetOption(&db, "quixote.cpu_threads", "zero", &error) == ADBC_STATUS_INVALID_ARGUMENT);
  error.release(&error);
  OK(driver.DatabaseInit(&db, &ok_error));
  struct AdbcConnection conn = {0};
  OK(driver.ConnectionNew(&conn, &ok_error));
  OK(driver.ConnectionInit(&conn, &db, &ok_error));
  CHECK(driver.ConnectionSetOption(&conn, ADBC_CONNECTION_OPTION_AUTOCOMMIT, ADBC_OPTION_VALUE_DISABLED, &error) ==
        ADBC_STATUS_NOT_IMPLEMENTED);
  error.release(&error);

  LegacyErrorLeavesPrivateFields(&conn);
  QueriesDdlAndParameters(&conn);
  BulkIngest(&conn);
  Metadata(&conn);
  ReExecuteInvalidatesOnlyTheOldStream(&conn);
  CancelIsOwnedByOneStatement(&conn);
  BindingAndIngestRules(&conn);
  SharedDatabaseCatalog(&db);
  ReleaseOrder(&db, &conn);

  OK(driver.ConnectionRelease(&conn, &ok_error));
  OK(driver.DatabaseRelease(&db, &ok_error));
  puts("adbc_test passed");
  return 0;
}

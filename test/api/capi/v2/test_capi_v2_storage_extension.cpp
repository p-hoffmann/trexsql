#include "test_capi_v2.hpp"

#include "duckdb/main/capi_v2/capi_v2_internal.hpp"
#include "duckdb/main/connection.hpp"

#include <algorithm>
#include <chrono>
#include <map>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// V2 storage extension tests: ATTACH ... (TYPE stor) serves a catalog whose
// schemas and tables come from callbacks, read-only unless the write
// callbacks are set. The fake remote has
// schemas Sales (Orders, Items, Bad, Ghost, Broken) and hr (people).
//
// Callbacks avoid Catch assertions (a REQUIRE would throw through the C
// boundary) and latch what they see into file-scope statics. Names carry a
// Stor prefix: this directory is a unity build.
// ---------------------------------------------------------------------------

namespace test_capi_v2 {

namespace {

struct StorObserved {
	int attach_calls = 0;
	int list_schema_calls = 0;
	std::map<std::string, int> list_table_calls;
	std::map<std::string, int> bind_calls;
	std::string attach_name;
	std::string attach_path;
	std::map<std::string, std::string> attach_options;
	std::string catalog_data_seen;
	std::string user_data_seen;
	int catalog_data_destroyed = 0;
	//! Created on the remote after the first listing.
	bool late_objects = false;
	//! Sales.Broken becomes readable.
	bool broken_fixed = false;
	//! The error code Sales.Broken fails with.
	DUCKDB_V2_ERROR broken_code = DUCKDB_V2_ERROR_IO_GENERAL;
	//! When set, Sales.Broken interrupts this connection's query before it fails, like a cancelled remote call.
	duckdb_v2_connection_handle broken_interrupts = nullptr;
};
StorObserved stor_observed;
//! The parquet file that w.files reads; the table is declined while it is empty.
std::string stor_files_path;

void StorReset() {
	stor_observed = StorObserved();
}

void StorDestroyCatalogData(void *data) {
	stor_observed.catalog_data_destroyed++;
	delete static_cast<std::string *>(data);
}

void StorFail(duckdb_v2_error_info_handle *err, const char *message,
              DUCKDB_V2_ERROR code = DUCKDB_V2_ERROR_IO_GENERAL) {
	duckdb_v2_error_info_set_code(*err, code);
	auto text = Convert(message);
	duckdb_v2_error_info_set_text(*err, &text);
}

void StorAttach(duckdb_v2_storage_attach_info_handle info, duckdb_v2_context_handle, duckdb_v2_error_info_handle *err) {
	stor_observed.attach_calls++;
	duckdb_v2_identifier_t name = {nullptr, 0};
	duckdb_v2_storage_attach_info_get_name(info, &name, err);
	stor_observed.attach_name = Convert(name);
	duckdb_v2_str path = {nullptr, 0};
	duckdb_v2_storage_attach_info_get_path(info, &path, err);
	stor_observed.attach_path = Convert(path);

	void *user_data = nullptr;
	duckdb_v2_storage_attach_info_get_user_data(info, &user_data, err);
	stor_observed.user_data_seen = user_data ? *static_cast<std::string *>(user_data) : "";

	idx_t count = 0;
	duckdb_v2_storage_attach_info_get_option_count(info, &count, err);
	std::string default_schema;
	for (idx_t i = 0; i < count; i++) {
		duckdb_v2_identifier_t option_name = {nullptr, 0};
		duckdb_v2_storage_attach_info_get_option_name(info, i, &option_name, err);
		duckdb_v2_value_handle value = nullptr;
		duckdb_v2_storage_attach_info_get_option_value(info, i, &value, err);
		auto rendered = Render(value);
		duckdb_v2_value_destroy(&value);
		stor_observed.attach_options[Convert(option_name)] = rendered;
		if (Convert(option_name) == "schema") {
			default_schema = rendered;
		}
	}
	if (stor_observed.attach_path == "refuse") {
		StorFail(err, "the remote refused the connection");
		return;
	}
	if (!default_schema.empty()) {
		auto schema = Convert(default_schema);
		duckdb_v2_storage_attach_info_set_default_schema(info, &schema, err);
	}
	duckdb_v2_opaque data {new std::string("remote:" + stor_observed.attach_path), StorDestroyCatalogData, nullptr};
	duckdb_v2_storage_attach_info_set_catalog_data(info, &data, err);
}

void StorListSchemas(duckdb_v2_storage_list_info_handle info, duckdb_v2_context_handle,
                     duckdb_v2_error_info_handle *err) {
	stor_observed.list_schema_calls++;
	// Not valid while listing schemas.
	duckdb_v2_identifier_t schema = {nullptr, 0};
	if (duckdb_v2_storage_list_info_get_schema_name(info, &schema, nullptr) == DUCKDB_V2_ERROR_NONE) {
		StorFail(err, "get_schema_name should fail while listing schemas");
		return;
	}
	for (auto name : {"Sales", "hr", "SALES"}) {
		auto ident = Convert(name);
		duckdb_v2_storage_list_info_add_name(info, &ident, err);
	}
	if (stor_observed.late_objects) {
		auto ident = Convert("late");
		duckdb_v2_storage_list_info_add_name(info, &ident, err);
	}
	void *catalog_data = nullptr;
	duckdb_v2_storage_list_info_get_catalog_data(info, &catalog_data, err);
	if (catalog_data && *static_cast<std::string *>(catalog_data) == "remote:writable") {
		auto ident = Convert("w");
		duckdb_v2_storage_list_info_add_name(info, &ident, err);
	}
}

void StorListTables(duckdb_v2_storage_list_info_handle info, duckdb_v2_context_handle,
                    duckdb_v2_error_info_handle *err) {
	void *catalog_data = nullptr;
	duckdb_v2_storage_list_info_get_catalog_data(info, &catalog_data, err);
	stor_observed.catalog_data_seen = catalog_data ? *static_cast<std::string *>(catalog_data) : "";

	duckdb_v2_identifier_t schema = {nullptr, 0};
	duckdb_v2_storage_list_info_get_schema_name(info, &schema, err);
	auto schema_name = Convert(schema);
	stor_observed.list_table_calls[schema_name]++;
	std::vector<const char *> tables;
	if (schema_name == "Sales") {
		tables = {"Orders", "Items", "Bad", "Ghost", "Broken", "Lateral"};
	} else if (schema_name == "hr") {
		tables = {"people"};
		if (stor_observed.late_objects) {
			tables.push_back("contracts");
		}
	} else if (schema_name == "late") {
		tables = {"arrivals"};
	} else if (schema_name == "w") {
		tables = {"pairs", "triples", "quoted", "files", "claimed", "amounts"};
	}
	for (auto table : tables) {
		auto ident = Convert(table);
		duckdb_v2_storage_list_info_add_name(info, &ident, err);
	}
}

DUCKDB_V2_ERROR StorSetFunction(duckdb_v2_storage_bind_info_handle info, const char *function,
                                duckdb_v2_error_info_handle *err) {
	duckdb_v2_identifier_t parts[1] = {Convert(function)};
	duckdb_v2_qname_handle name = nullptr;
	auto rc = duckdb_v2_qname_create(parts, 1, &name, err);
	if (rc != DUCKDB_V2_ERROR_NONE) {
		return rc;
	}
	rc = duckdb_v2_storage_bind_info_set_function_name(info, name, err);
	duckdb_v2_qname_destroy(&name);
	return rc;
}

void StorAddBigint(duckdb_v2_storage_bind_info_handle info, duckdb_v2_context_handle context, int64_t n,
                   duckdb_v2_error_info_handle *err) {
	duckdb_v2_factory_handle factory = nullptr;
	duckdb_v2_context_get_factory(context, &factory, nullptr);
	auto value = MakeInt64Value(factory, n);
	duckdb_v2_storage_bind_info_add_argument(info, value, err);
	duckdb_v2_value_destroy(&value);
}

void StorDeclareColumn(duckdb_v2_storage_bind_info_handle info, duckdb_v2_context_handle context, const char *name,
                       DUCKDB_V2_LOGICAL_TYPE_ID id, duckdb_v2_error_info_handle *err) {
	duckdb_v2_factory_handle factory = nullptr;
	duckdb_v2_context_get_factory(context, &factory, nullptr);
	auto type = MakeType(factory, id);
	auto column = Convert(name);
	duckdb_v2_storage_bind_info_add_column(info, &column, type, err);
	duckdb_v2_logical_type_destroy(&type);
}

// Reads no rows: repeat_row(<one value per column>, num_rows := 0).
void StorBindEmpty(duckdb_v2_storage_bind_info_handle info, duckdb_v2_context_handle context,
                   std::vector<DUCKDB_V2_LOGICAL_TYPE_ID> types, duckdb_v2_error_info_handle *err) {
	duckdb_v2_factory_handle factory = nullptr;
	duckdb_v2_context_get_factory(context, &factory, nullptr);
	StorSetFunction(info, "repeat_row", err);
	for (auto id : types) {
		duckdb_v2_value_handle value = nullptr;
		if (id == DUCKDB_V2_LOGICAL_TYPE_ID_DOUBLE) {
			REQUIRE(duckdb_v2_value_create_double(factory, 0, &value, nullptr) == DUCKDB_V2_ERROR_NONE);
		} else {
			value = id == DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER   ? MakeInt32Value(factory, 0)
			        : id == DUCKDB_V2_LOGICAL_TYPE_ID_BOOLEAN ? MakeBoolValue(factory, false)
			                                                  : MakeVarcharValue(factory, "");
		}
		duckdb_v2_storage_bind_info_add_argument(info, value, err);
		duckdb_v2_value_destroy(&value);
	}
	auto num_rows = MakeInt64Value(factory, 0);
	auto parameter = Convert("num_rows");
	duckdb_v2_storage_bind_info_add_named_argument(info, &parameter, num_rows, err);
	duckdb_v2_value_destroy(&num_rows);
}

void StorBindTable(duckdb_v2_storage_bind_info_handle info, duckdb_v2_context_handle context,
                   duckdb_v2_error_info_handle *err) {
	duckdb_v2_identifier_t schema = {nullptr, 0};
	duckdb_v2_storage_bind_info_get_schema_name(info, &schema, err);
	duckdb_v2_identifier_t table = {nullptr, 0};
	duckdb_v2_storage_bind_info_get_table_name(info, &table, err);
	auto qualified = Convert(schema) + "." + Convert(table);
	stor_observed.bind_calls[qualified]++;

	if (qualified == "Sales.Orders") {
		// Columns come from binding repeat(5, 3): one BIGINT column named "5".
		StorSetFunction(info, "repeat", err);
		StorAddBigint(info, context, 5, err);
		StorAddBigint(info, context, 3, err);
	} else if (qualified == "Sales.Items") {
		// Declared columns: the table is described without binding repeat.
		StorSetFunction(info, "repeat", err);
		StorAddBigint(info, context, 2, err);
		StorAddBigint(info, context, 2, err);
		StorDeclareColumn(info, context, "item_id", DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT, err);
	} else if (qualified == "Sales.Bad") {
		// Declared as VARCHAR, but repeat returns BIGINT.
		StorSetFunction(info, "repeat", err);
		StorAddBigint(info, context, 2, err);
		StorAddBigint(info, context, 2, err);
		StorDeclareColumn(info, context, "label", DUCKDB_V2_LOGICAL_TYPE_ID_VARCHAR, err);
	} else if (qualified == "Sales.Lateral") {
		// range is a table in-out function, which cannot back a table.
		StorSetFunction(info, "range", err);
		StorAddBigint(info, context, 3, err);
	} else if (qualified == "Sales.Broken") {
		if (!stor_observed.broken_fixed) {
			if (stor_observed.broken_interrupts) {
				duckdb_v2_connection_interrupt(stor_observed.broken_interrupts, nullptr);
			}
			StorFail(err, "the remote table is unreadable", stor_observed.broken_code);
			return;
		}
		StorSetFunction(info, "repeat", err);
		StorAddBigint(info, context, 9, err);
		StorAddBigint(info, context, 1, err);
	} else if (qualified == "hr.contracts" || qualified == "late.arrivals") {
		StorSetFunction(info, "repeat", err);
		StorAddBigint(info, context, 7, err);
		StorAddBigint(info, context, 2, err);
	} else if (qualified == "hr.people") {
		// A named argument.
		StorSetFunction(info, "test_all_types", err);
		duckdb_v2_factory_handle factory = nullptr;
		duckdb_v2_context_get_factory(context, &factory, nullptr);
		auto value = MakeBoolValue(factory, true);
		auto parameter = Convert("use_large_enum");
		duckdb_v2_storage_bind_info_add_named_argument(info, &parameter, value, err);
		duckdb_v2_value_destroy(&value);
	} else if (qualified == "w.pairs") {
		StorBindEmpty(info, context, {DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER, DUCKDB_V2_LOGICAL_TYPE_ID_VARCHAR}, err);
		StorDeclareColumn(info, context, "k", DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER, err);
		StorDeclareColumn(info, context, "v", DUCKDB_V2_LOGICAL_TYPE_ID_VARCHAR, err);
	} else if (qualified == "w.triples") {
		StorBindEmpty(
		    info, context,
		    {DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER, DUCKDB_V2_LOGICAL_TYPE_ID_VARCHAR, DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER},
		    err);
		StorDeclareColumn(info, context, "a", DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER, err);
		StorDeclareColumn(info, context, "b", DUCKDB_V2_LOGICAL_TYPE_ID_VARCHAR, err);
		StorDeclareColumn(info, context, "c", DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER, err);
	} else if (qualified == "w.quoted") {
		StorBindEmpty(info, context, {DUCKDB_V2_LOGICAL_TYPE_ID_VARCHAR, DUCKDB_V2_LOGICAL_TYPE_ID_BOOLEAN}, err);
		StorDeclareColumn(info, context, "Order \"Id\"", DUCKDB_V2_LOGICAL_TYPE_ID_VARCHAR, err);
		StorDeclareColumn(info, context, "flag", DUCKDB_V2_LOGICAL_TYPE_ID_BOOLEAN, err);
	} else if (qualified == "w.amounts") {
		StorBindEmpty(info, context, {DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER, DUCKDB_V2_LOGICAL_TYPE_ID_DOUBLE}, err);
		StorDeclareColumn(info, context, "id", DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER, err);
		StorDeclareColumn(info, context, "amount", DUCKDB_V2_LOGICAL_TYPE_ID_DOUBLE, err);
	} else if (qualified == "w.files" && !stor_files_path.empty()) {
		// read_parquet takes filters into the scan and has statistics.
		duckdb_v2_factory_handle factory = nullptr;
		duckdb_v2_context_get_factory(context, &factory, nullptr);
		StorSetFunction(info, "read_parquet", err);
		auto path = MakeVarcharValue(factory, stor_files_path.c_str());
		duckdb_v2_storage_bind_info_add_argument(info, path, err);
		duckdb_v2_value_destroy(&path);
	} else if (qualified == "w.claimed") {
		// stor_claim takes every filter over.
		StorSetFunction(info, "stor_claim", err);
	}
	// Ghost: declined.
}

int stor_user_data_destroyed = 0;
void StorDestroyUserData(void *data) {
	stor_user_data_destroyed++;
	delete static_cast<std::string *>(data);
}

duckdb_v2_storage_extension_handle StorCreate(duckdb_v2_factory_handle factory) {
	duckdb_v2_storage_extension_handle storage = nullptr;
	REQUIRE(duckdb_v2_storage_extension_create(factory, &storage, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_storage_extension_set_attach(storage, StorAttach, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_storage_extension_set_list_schemas(storage, StorListSchemas, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_storage_extension_set_list_tables(storage, StorListTables, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_storage_extension_set_bind_table(storage, StorBindTable, nullptr) == DUCKDB_V2_ERROR_NONE);
	return storage;
}

void StorRegister(EnvFixture &fx, const char *type_name = "stor") {
	auto storage = StorCreate(fx.factory);
	duckdb_v2_opaque user_data {new std::string("planted"), StorDestroyUserData, nullptr};
	REQUIRE(duckdb_v2_storage_extension_set_user_data(storage, &user_data, nullptr) == DUCKDB_V2_ERROR_NONE);
	auto name = Convert(type_name);
	REQUIRE(duckdb_v2_instance_register_storage_extension(fx.instance, &name, storage, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_storage_extension_destroy(&storage) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(storage == nullptr);
}

std::vector<int64_t> StorQueryI64(duckdb_v2_connection_handle conn, const char *sql) {
	duckdb_v2_result_handle result = nullptr;
	duckdb_v2_error_info_handle err = nullptr;
	auto rc = Query(conn, sql, &result, &err);
	if (rc != DUCKDB_V2_ERROR_NONE) {
		duckdb_v2_str text = {nullptr, 0};
		duckdb_v2_error_info_get_text(err, &text);
		auto message = Convert(text);
		duckdb_v2_error_info_destroy(&err);
		duckdb_v2_result_destroy(&result);
		FAIL(sql << ": " << message);
	}
	std::vector<int64_t> out;
	while (auto chunk = StepChunk(result)) {
		idx_t size = 0;
		duckdb_v2_data_chunk_get_size(chunk, &size, nullptr);
		duckdb_v2_vector_handle vec = nullptr;
		duckdb_v2_data_chunk_get_vector(chunk, 0, &vec, nullptr);
		duckdb_v2_vector_view view {};
		duckdb_v2_vector_get_view(vec, &view, nullptr);
		for (idx_t i = 0; i < size; i++) {
			out.push_back(static_cast<const int64_t *>(view.data)[SelAt(view.sel, i)]);
		}
		duckdb_v2_data_chunk_destroy(&chunk);
	}
	duckdb_v2_result_destroy(&result);
	return out;
}

std::vector<std::string> StorQueryStrings(duckdb_v2_connection_handle conn, const char *sql) {
	duckdb_v2_result_handle result = nullptr;
	REQUIRE(Query(conn, sql, &result) == DUCKDB_V2_ERROR_NONE);
	std::vector<std::string> out;
	while (auto chunk = StepChunk(result)) {
		idx_t size = 0;
		duckdb_v2_data_chunk_get_size(chunk, &size, nullptr);
		duckdb_v2_vector_handle vec = nullptr;
		duckdb_v2_data_chunk_get_vector(chunk, 0, &vec, nullptr);
		duckdb_v2_vector_view view {};
		duckdb_v2_vector_get_view(vec, &view, nullptr);
		for (idx_t i = 0; i < size; i++) {
			auto &bytes = static_cast<const duckdb_v2_bytes *>(view.data)[SelAt(view.sel, i)];
			out.push_back(Convert(Convert(bytes)));
		}
		duckdb_v2_data_chunk_destroy(&chunk);
	}
	duckdb_v2_result_destroy(&result);
	return out;
}

// Steps a result expected to fail and returns the error text, from execution (`rc`) or from stepping, or
// "<cancelled>" for an interrupted query. Destroys the result.
std::string StorDrainError(DUCKDB_V2_ERROR rc, duckdb_v2_result_handle result, duckdb_v2_error_info_handle err) {
	auto status = DUCKDB_V2_RESULT_STEP_STATUS_WAITING;
	while (rc == DUCKDB_V2_ERROR_NONE) {
		duckdb_v2_data_chunk_handle chunk = nullptr;
		rc = duckdb_v2_result_step(result, &chunk, &status, &err);
		if (chunk) {
			duckdb_v2_data_chunk_destroy(&chunk);
		}
		if (rc == DUCKDB_V2_ERROR_NONE && status == DUCKDB_V2_RESULT_STEP_STATUS_CANCELLED) {
			duckdb_v2_result_destroy(&result);
			return "<cancelled>";
		}
		if (rc != DUCKDB_V2_ERROR_NONE || status == DUCKDB_V2_RESULT_STEP_STATUS_FINISHED) {
			break;
		}
		if (status == DUCKDB_V2_RESULT_STEP_STATUS_WAITING) {
			rc = duckdb_v2_result_wait(result, &err);
		}
	}
	std::string message = "<no error>";
	if (rc != DUCKDB_V2_ERROR_NONE && err) {
		duckdb_v2_str text = {nullptr, 0};
		duckdb_v2_error_info_get_text(err, &text);
		message = Convert(text);
	}
	duckdb_v2_error_info_destroy(&err);
	duckdb_v2_result_destroy(&result);
	return message;
}

// Runs a statement expected to fail and returns the error text.
std::string StorErrorText(duckdb_v2_connection_handle conn, const char *sql) {
	duckdb_v2_result_handle result = nullptr;
	duckdb_v2_error_info_handle err = nullptr;
	auto rc = Query(conn, sql, &result, &err);
	return StorDrainError(rc, result, err);
}

duckdb_v2_prepared_statement_handle StorPrepare(duckdb_v2_connection_handle conn, const char *sql) {
	duckdb_v2_statement_iterator_handle iter = nullptr;
	REQUIRE(duckdb_v2_parse_sql(conn, sql, &iter, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_sql_statement_handle statement = nullptr;
	REQUIRE(duckdb_v2_statement_iterator_next(iter, &statement, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_statement_iterator_destroy(&iter);
	duckdb_v2_prepared_statement_handle prepared = nullptr;
	REQUIRE(duckdb_v2_prepared_statement_create(conn, statement, false, &prepared, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_sql_statement_destroy(&statement);
	return prepared;
}

// Executes a prepared statement and returns the error text, or "<no error>".
std::string StorExecutePrepared(duckdb_v2_prepared_statement_handle prepared) {
	duckdb_v2_result_handle result = nullptr;
	duckdb_v2_error_info_handle err = nullptr;
	auto rc = duckdb_v2_prepared_statement_execute(prepared, nullptr, nullptr, 0, &result, &err);
	return StorDrainError(rc, result, err);
}

bool StorContains(const std::string &haystack, const std::string &needle) {
	return haystack.find(needle) != std::string::npos;
}

// ---------------------------------------------------------------------------
// Writable remote: a database attached with the path "writable" also has
// schema w with tables pairs (k INTEGER, v VARCHAR), triples (a INTEGER,
// b VARCHAR, c INTEGER), quoted ("Order ""Id""" VARCHAR, flag BOOLEAN) and
// files (the parquet file at stor_files_path) and claimed (a BIGINT, read by
// stor_claim, whose filter pushdown takes every filter over). Scans of the first three
// return no rows; inserted rows land in stor_insert.rows. A DELETE runs its
// predicate against the local table shadow_<table> on a second connection.
// ---------------------------------------------------------------------------

using StorRow = std::vector<std::string>;

struct StorInsertObserved {
	int begin_calls = 0;
	int append_calls = 0;
	int finish_calls = 0;
	int state_destroyed = 0;
	//! The append call that reports an error; 0 for none.
	int fail_append_call = 0;
	std::string schema_seen;
	std::string table_seen;
	std::string catalog_data_seen;
	std::string user_data_seen;
	std::vector<std::string> columns_seen;
	bool state_seen_in_append = false;
	bool state_seen_in_finish = false;
	std::map<std::string, std::vector<StorRow>> rows;
};
StorInsertObserved stor_insert;

const char *const STOR_INSERT_STATE = "insert-state";

void StorDestroyInsertState(void *state) {
	stor_insert.state_destroyed++;
	delete static_cast<std::string *>(state);
}

bool StorHasInsertState(duckdb_v2_storage_insert_info_handle info, duckdb_v2_error_info_handle *err) {
	void *state = nullptr;
	duckdb_v2_storage_insert_info_get_state(info, &state, err);
	return state && *static_cast<std::string *>(state) == STOR_INSERT_STATE;
}

void StorInsertBegin(duckdb_v2_storage_insert_info_handle info, duckdb_v2_context_handle,
                     duckdb_v2_error_info_handle *err) {
	stor_insert.begin_calls++;
	duckdb_v2_identifier_t schema = {nullptr, 0};
	duckdb_v2_storage_insert_info_get_schema_name(info, &schema, err);
	stor_insert.schema_seen = Convert(schema);
	duckdb_v2_identifier_t table = {nullptr, 0};
	duckdb_v2_storage_insert_info_get_table_name(info, &table, err);
	stor_insert.table_seen = Convert(table);

	void *catalog_data = nullptr;
	duckdb_v2_storage_insert_info_get_catalog_data(info, &catalog_data, err);
	stor_insert.catalog_data_seen = catalog_data ? *static_cast<std::string *>(catalog_data) : "";
	void *user_data = nullptr;
	duckdb_v2_storage_insert_info_get_user_data(info, &user_data, err);
	stor_insert.user_data_seen = user_data ? *static_cast<std::string *>(user_data) : "";

	stor_insert.columns_seen.clear();
	idx_t count = 0;
	duckdb_v2_storage_insert_info_get_column_count(info, &count, err);
	for (idx_t i = 0; i < count; i++) {
		duckdb_v2_identifier_t name = {nullptr, 0};
		duckdb_v2_storage_insert_info_get_column_name(info, i, &name, err);
		duckdb_v2_logical_type_handle type = nullptr;
		duckdb_v2_storage_insert_info_get_column_type(info, i, &type, err);
		DUCKDB_V2_LOGICAL_TYPE_ID id = DUCKDB_V2_LOGICAL_TYPE_ID_INVALID;
		duckdb_v2_logical_type_get_id(type, &id, err);
		duckdb_v2_logical_type_destroy(&type);
		stor_insert.columns_seen.push_back(Convert(name) + (id == DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER   ? ":INTEGER"
		                                                    : id == DUCKDB_V2_LOGICAL_TYPE_ID_VARCHAR ? ":VARCHAR"
		                                                                                              : ":OTHER"));
	}
	// Out of range.
	duckdb_v2_identifier_t name = {nullptr, 0};
	if (duckdb_v2_storage_insert_info_get_column_name(info, count, &name, nullptr) == DUCKDB_V2_ERROR_NONE) {
		StorFail(err, "get_column_name should fail for an out-of-range index");
		return;
	}

	duckdb_v2_opaque state {new std::string(STOR_INSERT_STATE), StorDestroyInsertState, nullptr};
	duckdb_v2_storage_insert_info_set_state(info, &state, err);
}

void StorInsertAppend(duckdb_v2_storage_insert_info_handle info, duckdb_v2_data_chunk_handle chunk,
                      duckdb_v2_context_handle, duckdb_v2_error_info_handle *err) {
	stor_insert.append_calls++;
	stor_insert.state_seen_in_append = StorHasInsertState(info, err);
	if (stor_insert.append_calls == stor_insert.fail_append_call) {
		StorFail(err, "the remote rejected the rows");
		return;
	}
	duckdb_v2_identifier_t table = {nullptr, 0};
	duckdb_v2_storage_insert_info_get_table_name(info, &table, err);
	auto &rows = stor_insert.rows[Convert(table)];

	idx_t size = 0;
	duckdb_v2_data_chunk_get_size(chunk, &size, err);
	idx_t column_count = 0;
	duckdb_v2_data_chunk_get_vector_count(chunk, &column_count, err);
	auto first = rows.size();
	rows.resize(first + size, StorRow(column_count));
	for (idx_t col = 0; col < column_count; col++) {
		duckdb_v2_logical_type_handle type = nullptr;
		duckdb_v2_storage_insert_info_get_column_type(info, col, &type, err);
		DUCKDB_V2_LOGICAL_TYPE_ID id = DUCKDB_V2_LOGICAL_TYPE_ID_INVALID;
		duckdb_v2_logical_type_get_id(type, &id, err);
		duckdb_v2_logical_type_destroy(&type);

		duckdb_v2_vector_handle vec = nullptr;
		duckdb_v2_data_chunk_get_vector(chunk, col, &vec, err);
		duckdb_v2_vector_view view {};
		duckdb_v2_vector_get_view(vec, &view, err);
		for (idx_t i = 0; i < size; i++) {
			auto idx = SelAt(view.sel, i);
			auto &cell = rows[first + i][col];
			if (!RowValid(view, idx)) {
				cell = "NULL";
			} else if (id == DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER) {
				cell = std::to_string(static_cast<const int32_t *>(view.data)[idx]);
			} else if (id == DUCKDB_V2_LOGICAL_TYPE_ID_VARCHAR) {
				cell = Convert(Convert(static_cast<const duckdb_v2_bytes *>(view.data)[idx]));
			} else {
				StorFail(err, "unexpected column type");
				return;
			}
		}
	}
}

void StorInsertFinish(duckdb_v2_storage_insert_info_handle info, duckdb_v2_context_handle,
                      duckdb_v2_error_info_handle *err) {
	stor_insert.finish_calls++;
	stor_insert.state_seen_in_finish = StorHasInsertState(info, err);
}

struct StorDeleteObserved {
	int calls = 0;
	std::vector<std::string> predicates;
	std::string schema_seen;
	std::string table_seen;
	std::string catalog_data_seen;
	std::string user_data_seen;
	//! Runs the predicates against the shadow tables.
	duckdb::unique_ptr<duckdb::Connection> shadow;
};
StorDeleteObserved stor_delete;

void StorDelete(duckdb_v2_storage_delete_info_handle info, duckdb_v2_context_handle, duckdb_v2_error_info_handle *err) {
	stor_delete.calls++;
	duckdb_v2_identifier_t schema = {nullptr, 0};
	duckdb_v2_storage_delete_info_get_schema_name(info, &schema, err);
	stor_delete.schema_seen = Convert(schema);
	duckdb_v2_identifier_t table = {nullptr, 0};
	duckdb_v2_storage_delete_info_get_table_name(info, &table, err);
	stor_delete.table_seen = Convert(table);
	void *catalog_data = nullptr;
	duckdb_v2_storage_delete_info_get_catalog_data(info, &catalog_data, err);
	stor_delete.catalog_data_seen = catalog_data ? *static_cast<std::string *>(catalog_data) : "";
	void *user_data = nullptr;
	duckdb_v2_storage_delete_info_get_user_data(info, &user_data, err);
	stor_delete.user_data_seen = user_data ? *static_cast<std::string *>(user_data) : "";

	duckdb_v2_str predicate = {nullptr, 0};
	duckdb_v2_storage_delete_info_get_predicate(info, &predicate, err);
	auto text = Convert(predicate);
	stor_delete.predicates.push_back(text);

	auto sql = "DELETE FROM shadow_" + stor_delete.table_seen;
	if (!text.empty()) {
		sql += " WHERE " + text;
	}
	auto result = stor_delete.shadow->Query(sql);
	if (result->HasError()) {
		StorFail(err, result->GetError().c_str());
		return;
	}
	auto chunk = result->FetchRaw();
	duckdb_v2_storage_delete_info_set_row_count(info, chunk->GetValue(0, 0).GetValue<idx_t>(), err);
}

void StorRegisterWritable(EnvFixture &fx, bool deletes = true) {
	auto storage = StorCreate(fx.factory);
	REQUIRE(duckdb_v2_storage_extension_set_insert(storage, StorInsertBegin, StorInsertAppend, StorInsertFinish,
	                                               nullptr) == DUCKDB_V2_ERROR_NONE);
	if (deletes) {
		REQUIRE(duckdb_v2_storage_extension_set_delete(storage, StorDelete, nullptr) == DUCKDB_V2_ERROR_NONE);
	}
	duckdb_v2_opaque user_data {new std::string("planted"), StorDestroyUserData, nullptr};
	REQUIRE(duckdb_v2_storage_extension_set_user_data(storage, &user_data, nullptr) == DUCKDB_V2_ERROR_NONE);
	auto name = Convert("stor");
	REQUIRE(duckdb_v2_instance_register_storage_extension(fx.instance, &name, storage, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_storage_extension_destroy(&storage) == DUCKDB_V2_ERROR_NONE);
}

} // namespace

TEST_CASE("V2 storage extension: ATTACH serves schemas and tables from callbacks", "[capi_v2][storage_extension]") {
	EnvFixture fx;
	StorReset();
	StorRegister(fx);

	ExecSQL(fx.conn, "ATTACH 'remote-db' AS r (TYPE stor, SCHEMA 'Sales', PASSWORD 'pw')");
	REQUIRE(stor_observed.attach_calls == 1);
	REQUIRE(stor_observed.attach_name == "r");
	REQUIRE(stor_observed.attach_path == "remote-db");
	REQUIRE(stor_observed.user_data_seen == "planted");
	REQUIRE(stor_observed.attach_options.size() == 2);
	REQUIRE(stor_observed.attach_options["password"] == "pw");
	REQUIRE(stor_observed.attach_options["schema"] == "Sales");
	// Nothing is listed until something is looked up.
	REQUIRE(stor_observed.list_schema_calls == 0);

	REQUIRE(StorQueryI64(fx.conn, "SELECT * FROM r.Sales.Orders ORDER BY 1") == std::vector<int64_t> {5, 5, 5});
	REQUIRE(stor_observed.catalog_data_seen == "remote:remote-db");
	// Names resolve case-insensitively; the default schema serves two-part names.
	REQUIRE(StorQueryI64(fx.conn, "SELECT * FROM r.sales.ORDERS ORDER BY 1") == std::vector<int64_t> {5, 5, 5});
	REQUIRE(StorQueryI64(fx.conn, "SELECT * FROM r.Orders ORDER BY 1") == std::vector<int64_t> {5, 5, 5});
	// Projection and filters run over the bound columns.
	REQUIRE(StorQueryI64(fx.conn, "SELECT \"5\" + 1 FROM r.Sales.Orders WHERE \"5\" > 4") ==
	        std::vector<int64_t> {6, 6, 6});
	REQUIRE(StorQueryI64(fx.conn, "SELECT count(*) FROM r.Sales.Orders WHERE \"5\" > 5") == std::vector<int64_t> {0});
	// Declared columns rename the function's output.
	REQUIRE(StorQueryI64(fx.conn, "SELECT item_id FROM r.Sales.Items ORDER BY item_id") == std::vector<int64_t> {2, 2});
	// A named argument reaches the function.
	REQUIRE(StorQueryI64(fx.conn, "SELECT count(*) FROM r.hr.people") == std::vector<int64_t> {3});

	// Each callback ran once per name, however often the name was used.
	REQUIRE(stor_observed.list_schema_calls == 1);
	REQUIRE(stor_observed.list_table_calls["Sales"] == 1);
	REQUIRE(stor_observed.list_table_calls["hr"] == 1);
	REQUIRE(stor_observed.bind_calls["Sales.Orders"] == 1);
	REQUIRE(stor_observed.bind_calls["Sales.Items"] == 1);

	// USE makes the default schema the search path.
	ExecSQL(fx.conn, "USE r");
	REQUIRE(StorQueryI64(fx.conn, "SELECT * FROM Orders ORDER BY 1") == std::vector<int64_t> {5, 5, 5});
	ExecSQL(fx.conn, "USE memory");
}

TEST_CASE("V2 storage extension: listings, unknown tables and errors", "[capi_v2][storage_extension]") {
	EnvFixture fx;
	StorReset();
	StorRegister(fx);
	ExecSQL(fx.conn, "ATTACH 'remote-db' AS r (TYPE stor)");

	// The duplicate SALES spelling is kept once.
	REQUIRE(
	    StorQueryStrings(fx.conn, "SELECT schema_name FROM duckdb_schemas() WHERE database_name = 'r' ORDER BY 1") ==
	    std::vector<std::string> {"Sales", "hr"});
	// Declined (Ghost) and failing (Broken) tables are left out of listings; Bad is listed from its declaration.
	REQUIRE(StorQueryStrings(fx.conn,
	                         "SELECT schema_name || '.' || table_name FROM duckdb_tables() WHERE database_name = 'r' "
	                         "ORDER BY 1") ==
	        std::vector<std::string> {"Sales.Bad", "Sales.Items", "Sales.Orders", "hr.people"});

	REQUIRE(StorContains(StorErrorText(fx.conn, "SELECT * FROM r.Sales.Ghost"), "Ghost"));
	REQUIRE(StorContains(StorErrorText(fx.conn, "SELECT * FROM r.Sales.Nope"), "Nope"));
	REQUIRE(StorContains(StorErrorText(fx.conn, "SELECT * FROM r.Nope.Orders"), "Nope"));
	REQUIRE(StorContains(StorErrorText(fx.conn, "SELECT * FROM r.Sales.Broken"), "the remote table is unreadable"));
	// A failed bind is not cached: the next lookup asks again.
	auto broken_calls = stor_observed.bind_calls["Sales.Broken"];
	StorErrorText(fx.conn, "SELECT * FROM r.Sales.Broken");
	REQUIRE(stor_observed.bind_calls["Sales.Broken"] == broken_calls + 1);
	// Declared columns that do not match the function fail the scan.
	auto bad = StorErrorText(fx.conn, "SELECT * FROM r.Sales.Bad");
	REQUIRE(StorContains(bad, "label"));
	REQUIRE(StorContains(bad, "VARCHAR"));
	REQUIRE(StorContains(StorErrorText(fx.conn, "SELECT * FROM r.Sales.Lateral"), "in-out"));
	// Without a SCHEMA option the default schema is main, which the remote does not have.
	REQUIRE(StorErrorText(fx.conn, "SELECT * FROM r.Orders") != "<no error>");
	// A typo suggests by name.
	REQUIRE(StorContains(StorErrorText(fx.conn, "SELECT * FROM r.Sales.Orderz"), "Orders"));
}

TEST_CASE("V2 storage extension: objects created after the listing are found", "[capi_v2][storage_extension]") {
	EnvFixture fx;
	StorReset();
	StorRegister(fx);
	ExecSQL(fx.conn, "ATTACH 'remote-db' AS r (TYPE stor)");

	REQUIRE(StorQueryI64(fx.conn, "SELECT count(*) FROM r.hr.people") == std::vector<int64_t> {3});
	REQUIRE(stor_observed.list_schema_calls == 1);
	REQUIRE(stor_observed.list_table_calls["hr"] == 1);

	// A miss asks the remote again, and still fails when the remote does not have the name.
	REQUIRE(StorContains(StorErrorText(fx.conn, "SELECT * FROM r.hr.contracts"), "contracts"));
	REQUIRE(stor_observed.list_table_calls["hr"] > 1);
	REQUIRE(StorContains(StorErrorText(fx.conn, "SELECT * FROM r.late.arrivals"), "late"));
	REQUIRE(stor_observed.list_schema_calls > 1);

	stor_observed.late_objects = true;
	auto table_calls = stor_observed.list_table_calls["hr"];
	auto schema_calls = stor_observed.list_schema_calls;
	REQUIRE(StorQueryI64(fx.conn, "SELECT * FROM r.hr.contracts ORDER BY 1") == std::vector<int64_t> {7, 7});
	REQUIRE(StorQueryI64(fx.conn, "SELECT * FROM r.late.arrivals ORDER BY 1") == std::vector<int64_t> {7, 7});
	REQUIRE(stor_observed.list_table_calls["hr"] == table_calls + 1);
	REQUIRE(stor_observed.list_schema_calls == schema_calls + 1);

	// Once listed, a name does not ask again, and earlier names keep working.
	REQUIRE(StorQueryI64(fx.conn, "SELECT * FROM r.hr.contracts ORDER BY 1") == std::vector<int64_t> {7, 7});
	REQUIRE(StorQueryI64(fx.conn, "SELECT * FROM r.late.arrivals ORDER BY 1") == std::vector<int64_t> {7, 7});
	REQUIRE(StorQueryI64(fx.conn, "SELECT count(*) FROM r.hr.people") == std::vector<int64_t> {3});
	REQUIRE(stor_observed.list_table_calls["hr"] == table_calls + 1);
	REQUIRE(stor_observed.list_table_calls["late"] == 1);
	REQUIRE(stor_observed.list_schema_calls == schema_calls + 1);
	REQUIRE(StorQueryStrings(fx.conn,
	                         "SELECT table_name FROM duckdb_tables() WHERE database_name = 'r' AND schema_name = 'hr' "
	                         "ORDER BY 1") == std::vector<std::string> {"contracts", "people"});
}

TEST_CASE("V2 storage extension: a table that fails to bind is not retried by later listings",
          "[capi_v2][storage_extension]") {
	EnvFixture fx;
	StorReset();
	StorRegister(fx);
	ExecSQL(fx.conn, "ATTACH 'remote-db' AS r (TYPE stor)");

	auto listing = "SELECT schema_name || '.' || table_name FROM duckdb_tables() WHERE database_name = 'r' ORDER BY 1";
	auto healthy = std::vector<std::string> {"Sales.Bad", "Sales.Items", "Sales.Orders", "hr.people"};
	REQUIRE(StorQueryStrings(fx.conn, listing) == healthy);
	auto broken_calls = stor_observed.bind_calls["Sales.Broken"];
	auto lateral_calls = stor_observed.bind_calls["Sales.Lateral"];
	REQUIRE(broken_calls >= 1);
	REQUIRE(lateral_calls >= 1);
	auto healthy_calls = stor_observed.bind_calls;

	REQUIRE(StorQueryStrings(fx.conn, listing) == healthy);
	REQUIRE(StorQueryStrings(fx.conn, "SELECT table_name FROM information_schema.tables WHERE table_catalog = 'r' "
	                                  "ORDER BY 1") == std::vector<std::string> {"Bad", "Items", "Orders", "people"});
	REQUIRE(stor_observed.bind_calls["Sales.Broken"] == broken_calls);
	REQUIRE(stor_observed.bind_calls["Sales.Lateral"] == lateral_calls);
	for (auto table : {"Sales.Bad", "Sales.Items", "Sales.Orders", "hr.people"}) {
		INFO(table);
		REQUIRE(stor_observed.bind_calls[table] == healthy_calls[table]);
	}
}

TEST_CASE("V2 storage extension: a lookup by name retries a table that failed during a listing",
          "[capi_v2][storage_extension]") {
	EnvFixture fx;
	StorReset();
	StorRegister(fx);
	ExecSQL(fx.conn, "ATTACH 'remote-db' AS r (TYPE stor)");

	auto listing = "SELECT schema_name || '.' || table_name FROM duckdb_tables() WHERE database_name = 'r' ORDER BY 1";
	REQUIRE(StorQueryStrings(fx.conn, listing) ==
	        std::vector<std::string> {"Sales.Bad", "Sales.Items", "Sales.Orders", "hr.people"});
	auto broken_calls = stor_observed.bind_calls["Sales.Broken"];

	REQUIRE(StorContains(StorErrorText(fx.conn, "SELECT * FROM r.Sales.Broken"), "the remote table is unreadable"));
	REQUIRE(stor_observed.bind_calls["Sales.Broken"] == broken_calls + 1);

	stor_observed.broken_fixed = true;
	REQUIRE(StorQueryI64(fx.conn, "SELECT * FROM r.Sales.Broken") == std::vector<int64_t> {9});
	REQUIRE(StorQueryStrings(fx.conn, listing) ==
	        std::vector<std::string> {"Sales.Bad", "Sales.Broken", "Sales.Items", "Sales.Orders", "hr.people"});
}

TEST_CASE("V2 storage extension: listings retry a failed table once the retry interval has passed",
          "[capi_v2][storage_extension]") {
	EnvFixture fx;
	StorReset();
	StorRegister(fx);
	ExecSQL(fx.conn, "ATTACH 'remote-db' AS r (TYPE stor)");

	auto listing = "SELECT schema_name || '.' || table_name FROM duckdb_tables() WHERE database_name = 'r' ORDER BY 1";
	auto healthy = std::vector<std::string> {"Sales.Bad", "Sales.Items", "Sales.Orders", "hr.people"};
	REQUIRE(StorQueryStrings(fx.conn, listing) == healthy);
	auto broken_calls = stor_observed.bind_calls["Sales.Broken"];

	auto interval = duckdb::capiv2::STORAGE_LISTING_FAILED_BIND_RETRY_INTERVAL;
	duckdb::capiv2::StorageClockAdvance(interval / 2);
	REQUIRE(StorQueryStrings(fx.conn, listing) == healthy);
	REQUIRE(stor_observed.bind_calls["Sales.Broken"] == broken_calls);

	duckdb::capiv2::StorageClockAdvance(interval);
	REQUIRE(StorQueryStrings(fx.conn, listing) == healthy);
	REQUIRE(stor_observed.bind_calls["Sales.Broken"] == broken_calls + 1);
	// Still failing: skipped for another interval.
	REQUIRE(StorQueryStrings(fx.conn, listing) == healthy);
	REQUIRE(stor_observed.bind_calls["Sales.Broken"] == broken_calls + 1);

	// Once readable, the first listing after the interval includes it.
	stor_observed.broken_fixed = true;
	duckdb::capiv2::StorageClockAdvance(interval * 2);
	REQUIRE(StorQueryStrings(fx.conn, listing) ==
	        std::vector<std::string> {"Sales.Bad", "Sales.Broken", "Sales.Items", "Sales.Orders", "hr.people"});
}

TEST_CASE("V2 storage extension: errors unrelated to the table are not remembered by listings",
          "[capi_v2][storage_extension]") {
	EnvFixture fx;
	StorReset();
	StorRegister(fx);
	ExecSQL(fx.conn, "ATTACH 'remote-db' AS r (TYPE stor)");

	auto listing = "SELECT schema_name || '.' || table_name FROM duckdb_tables() WHERE database_name = 'r' ORDER BY 1";
	auto healthy = std::vector<std::string> {"Sales.Bad", "Sales.Items", "Sales.Orders", "hr.people"};

	// Out of memory and internal errors leave the table out of the listing without remembering it.
	for (auto code : {DUCKDB_V2_ERROR_RESOURCE_OUT_OF_MEMORY, DUCKDB_V2_ERROR_RUNTIME_INTERNAL}) {
		stor_observed.broken_code = code;
		auto broken_calls = stor_observed.bind_calls["Sales.Broken"];
		REQUIRE(StorQueryStrings(fx.conn, listing) == healthy);
		REQUIRE(StorQueryStrings(fx.conn, listing) == healthy);
		REQUIRE(stor_observed.bind_calls["Sales.Broken"] == broken_calls + 2);
	}

	// An interrupt reported by the callback stops the listing.
	stor_observed.broken_code = DUCKDB_V2_ERROR_RUNTIME_INTERRUPT;
	REQUIRE(StorContains(StorErrorText(fx.conn, listing), "the remote table is unreadable"));
	auto broken_calls = stor_observed.bind_calls["Sales.Broken"];
	stor_observed.broken_code = DUCKDB_V2_ERROR_IO_GENERAL;
	REQUIRE(StorQueryStrings(fx.conn, listing) == healthy);
	REQUIRE(stor_observed.bind_calls["Sales.Broken"] == broken_calls + 1);

	// A bind that fails because the query was interrupted stops the listing and is not remembered.
	stor_observed.broken_interrupts = fx.conn;
	// The IO failure above is remembered; let it expire.
	duckdb::capiv2::StorageClockAdvance(duckdb::capiv2::STORAGE_LISTING_FAILED_BIND_RETRY_INTERVAL * 2);
	broken_calls = stor_observed.bind_calls["Sales.Broken"];
	REQUIRE(StorErrorText(fx.conn, listing) == "<cancelled>");
	REQUIRE(stor_observed.bind_calls["Sales.Broken"] == broken_calls + 1);
	stor_observed.broken_interrupts = nullptr;
	REQUIRE(StorQueryStrings(fx.conn, listing) == healthy);
	REQUIRE(stor_observed.bind_calls["Sales.Broken"] == broken_calls + 2);
}

TEST_CASE("V2 storage extension: the catalog is read-only", "[capi_v2][storage_extension]") {
	EnvFixture fx;
	StorReset();
	StorRegister(fx);
	ExecSQL(fx.conn, "ATTACH 'remote-db' AS r (TYPE stor)");

	for (auto sql :
	     {"CREATE TABLE r.Sales.t (i INTEGER)", "CREATE SCHEMA r.s", "CREATE VIEW r.Sales.v AS SELECT 1",
	      "INSERT INTO r.Sales.Orders VALUES (1)", "DELETE FROM r.Sales.Orders", "UPDATE r.Sales.Orders SET \"5\" = 1",
	      "DROP TABLE r.Sales.Orders", "CREATE TABLE r.Sales.t2 AS SELECT 1"}) {
		INFO(sql);
		REQUIRE(StorErrorText(fx.conn, sql) != "<no error>");
	}
	REQUIRE(StorContains(StorErrorText(fx.conn, "CREATE TABLE r.Sales.t (i INTEGER)"), "read-only"));
	// Still readable afterwards.
	REQUIRE(StorQueryI64(fx.conn, "SELECT count(*) FROM r.Sales.Orders") == std::vector<int64_t> {3});
}

TEST_CASE("V2 storage extension: attach failure, detach and re-attach", "[capi_v2][storage_extension]") {
	EnvFixture fx;
	StorReset();
	StorRegister(fx);

	REQUIRE(
	    StorContains(StorErrorText(fx.conn, "ATTACH 'refuse' AS r (TYPE stor)"), "the remote refused the connection"));
	REQUIRE(StorErrorText(fx.conn, "SELECT * FROM r.Sales.Orders") != "<no error>");

	ExecSQL(fx.conn, "ATTACH 'remote-db' AS r (TYPE stor)");
	REQUIRE(StorQueryI64(fx.conn, "SELECT count(*) FROM r.Sales.Orders") == std::vector<int64_t> {3});
	REQUIRE(stor_observed.catalog_data_destroyed == 0);
	ExecSQL(fx.conn, "DETACH r");
	REQUIRE(stor_observed.catalog_data_destroyed == 1);

	// A new ATTACH starts over: everything is listed and bound again.
	ExecSQL(fx.conn, "ATTACH 'remote-db' AS r (TYPE stor)");
	REQUIRE(StorQueryI64(fx.conn, "SELECT count(*) FROM r.Sales.Orders") == std::vector<int64_t> {3});
	REQUIRE(stor_observed.list_schema_calls == 2);
	REQUIRE(stor_observed.bind_calls["Sales.Orders"] == 2);

	// Two databases of the same type are independent.
	ExecSQL(fx.conn, "ATTACH 'other-db' AS o (TYPE STOR)");
	REQUIRE(StorQueryI64(fx.conn, "SELECT count(*) FROM o.hr.people") == std::vector<int64_t> {3});
	REQUIRE(stor_observed.catalog_data_seen == "remote:other-db");
}

TEST_CASE("V2 storage extension: the type prefix of the path selects the extension", "[capi_v2][storage_extension]") {
	EnvFixture fx;
	StorReset();
	StorRegister(fx);
	ExecSQL(fx.conn, "ATTACH 'stor:remote-db' AS r");
	REQUIRE(stor_observed.attach_path == "remote-db");
	REQUIRE(StorQueryI64(fx.conn, "SELECT count(*) FROM r.Sales.Orders") == std::vector<int64_t> {3});
}

TEST_CASE("V2 storage extension: registration", "[capi_v2][storage_extension]") {
	EnvFixture fx;
	StorReset();
	stor_user_data_destroyed = 0;
	{
		EnvFixture inner;
		StorRegister(inner);
		REQUIRE(stor_user_data_destroyed == 0);
	}
	// Destroyed with the instance.
	REQUIRE(stor_user_data_destroyed == 1);

	StorRegister(fx);
	// The type name is taken.
	{
		auto storage = StorCreate(fx.factory);
		auto name = Convert("STOR");
		REQUIRE(duckdb_v2_instance_register_storage_extension(fx.instance, &name, storage, nullptr) ==
		        DUCKDB_V2_ERROR_INPUT_INVALID);
		duckdb_v2_storage_extension_destroy(&storage);
	}
	// Every callback is required.
	{
		duckdb_v2_storage_extension_handle storage = nullptr;
		REQUIRE(duckdb_v2_storage_extension_create(fx.factory, &storage, nullptr) == DUCKDB_V2_ERROR_NONE);
		REQUIRE(duckdb_v2_storage_extension_set_attach(storage, StorAttach, nullptr) == DUCKDB_V2_ERROR_NONE);
		auto name = Convert("partial");
		REQUIRE(duckdb_v2_instance_register_storage_extension(fx.instance, &name, storage, nullptr) ==
		        DUCKDB_V2_ERROR_INPUT_INVALID);
		duckdb_v2_storage_extension_destroy(&storage);
	}
	// A handle registers once.
	{
		auto storage = StorCreate(fx.factory);
		auto name = Convert("first");
		REQUIRE(duckdb_v2_instance_register_storage_extension(fx.instance, &name, storage, nullptr) ==
		        DUCKDB_V2_ERROR_NONE);
		auto name2 = Convert("second");
		REQUIRE(duckdb_v2_instance_register_storage_extension(fx.instance, &name2, storage, nullptr) ==
		        DUCKDB_V2_ERROR_INPUT_INVALID);
		duckdb_v2_storage_extension_destroy(&storage);
	}
	// Null arguments and destroy null-safety.
	duckdb_v2_storage_extension_handle storage = nullptr;
	REQUIRE(duckdb_v2_storage_extension_create(nullptr, &storage, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_storage_extension_create(fx.factory, nullptr, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_storage_extension_destroy(nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_storage_extension_destroy(&storage) == DUCKDB_V2_ERROR_NONE);
}

TEST_CASE("V2 storage extension: INSERT hands rows to the insert callbacks", "[capi_v2][storage_extension]") {
	EnvFixture fx;
	StorReset();
	stor_insert = StorInsertObserved();
	StorRegisterWritable(fx);
	ExecSQL(fx.conn, "ATTACH 'writable' AS r (TYPE stor)");

	REQUIRE(StorQueryI64(fx.conn, "INSERT INTO r.W.Pairs VALUES (1, 'a'), (2, 'b')") == std::vector<int64_t> {2});
	REQUIRE(stor_insert.begin_calls == 1);
	REQUIRE(stor_insert.append_calls == 1);
	REQUIRE(stor_insert.finish_calls == 1);
	REQUIRE(stor_insert.state_destroyed == 1);
	REQUIRE(stor_insert.state_seen_in_append);
	REQUIRE(stor_insert.state_seen_in_finish);
	// Names come with the casing the list callbacks reported.
	REQUIRE(stor_insert.schema_seen == "w");
	REQUIRE(stor_insert.table_seen == "pairs");
	REQUIRE(stor_insert.catalog_data_seen == "remote:writable");
	REQUIRE(stor_insert.user_data_seen == "planted");
	REQUIRE(stor_insert.columns_seen == std::vector<std::string> {"k:INTEGER", "v:VARCHAR"});
	REQUIRE(stor_insert.rows["pairs"] == std::vector<StorRow> {{"1", "a"}, {"2", "b"}});

	// Many chunks, cast to the column types.
	REQUIRE(StorQueryI64(fx.conn, "INSERT INTO r.w.pairs SELECT i, i::VARCHAR FROM range(5000) r(i)") ==
	        std::vector<int64_t> {5000});
	REQUIRE(stor_insert.begin_calls == 2);
	REQUIRE(stor_insert.append_calls > 2);
	REQUIRE(stor_insert.finish_calls == 2);
	REQUIRE(stor_insert.state_destroyed == 2);
	auto &rows = stor_insert.rows["pairs"];
	REQUIRE(rows.size() == 5002);
	std::vector<bool> seen(5000, false);
	for (idx_t i = 2; i < rows.size(); i++) {
		REQUIRE(rows[i][0] == rows[i][1]);
		seen[std::stoi(rows[i][0])] = true;
	}
	REQUIRE(std::find(seen.begin(), seen.end(), false) == seen.end());

	// An empty INSERT still begins and finishes.
	REQUIRE(StorQueryI64(fx.conn, "INSERT INTO r.w.pairs SELECT 1, 'x' WHERE false") == std::vector<int64_t> {0});
	REQUIRE(stor_insert.begin_calls == 3);
	REQUIRE(stor_insert.finish_calls == 3);
	REQUIRE(stor_insert.state_destroyed == 3);
	REQUIRE(rows.size() == 5002);
}

TEST_CASE("V2 storage extension: INSERT reorders and fills omitted columns", "[capi_v2][storage_extension]") {
	EnvFixture fx;
	StorReset();
	stor_insert = StorInsertObserved();
	StorRegisterWritable(fx);
	ExecSQL(fx.conn, "ATTACH 'writable' AS r (TYPE stor)");

	REQUIRE(StorQueryI64(fx.conn, "INSERT INTO r.w.triples (c, a) VALUES (3, 1)") == std::vector<int64_t> {1});
	REQUIRE(StorQueryI64(fx.conn, "INSERT INTO r.w.triples (b) SELECT 'only-b'") == std::vector<int64_t> {1});
	REQUIRE(StorQueryI64(fx.conn, "INSERT INTO r.w.triples BY NAME SELECT 'x' AS b, 7 AS c") ==
	        std::vector<int64_t> {1});
	REQUIRE(StorQueryI64(fx.conn, "INSERT INTO r.w.triples DEFAULT VALUES") == std::vector<int64_t> {1});
	REQUIRE(stor_insert.columns_seen == std::vector<std::string> {"a:INTEGER", "b:VARCHAR", "c:INTEGER"});
	REQUIRE(stor_insert.rows["triples"] ==
	        std::vector<StorRow> {
	            {"1", "NULL", "3"}, {"NULL", "only-b", "NULL"}, {"NULL", "x", "7"}, {"NULL", "NULL", "NULL"}});
}

TEST_CASE("V2 storage extension: a failing append aborts the INSERT", "[capi_v2][storage_extension]") {
	EnvFixture fx;
	StorReset();
	stor_insert = StorInsertObserved();
	StorRegisterWritable(fx);
	ExecSQL(fx.conn, "ATTACH 'writable' AS r (TYPE stor)");

	stor_insert.fail_append_call = 2;
	REQUIRE(StorContains(StorErrorText(fx.conn, "INSERT INTO r.w.pairs SELECT i, i::VARCHAR FROM range(5000) r(i)"),
	                     "the remote rejected the rows"));
	REQUIRE(stor_insert.begin_calls == 1);
	REQUIRE(stor_insert.append_calls == 2);
	REQUIRE(stor_insert.finish_calls == 0);
	REQUIRE(stor_insert.state_destroyed == 1);

	// The connection is usable afterwards.
	stor_insert.fail_append_call = 0;
	REQUIRE(StorQueryI64(fx.conn, "INSERT INTO r.w.pairs VALUES (1, 'a')") == std::vector<int64_t> {1});
	REQUIRE(stor_insert.finish_calls == 1);
	REQUIRE(stor_insert.state_destroyed == 2);
}

TEST_CASE("V2 storage extension: a failed prepared INSERT releases its state when the query ends",
          "[capi_v2][storage_extension]") {
	EnvFixture fx;
	StorReset();
	stor_insert = StorInsertObserved();
	StorRegisterWritable(fx);
	ExecSQL(fx.conn, "ATTACH 'writable' AS r (TYPE stor)");

	auto prepared = StorPrepare(fx.conn, "INSERT INTO r.w.pairs SELECT i, i::VARCHAR FROM range(5000) r(i)");
	stor_insert.fail_append_call = 2;
	REQUIRE(StorContains(StorExecutePrepared(prepared), "the remote rejected the rows"));
	REQUIRE(stor_insert.finish_calls == 0);
	// Released although the prepared statement, which owns the plan, is still alive.
	REQUIRE(stor_insert.state_destroyed == 1);

	stor_insert.fail_append_call = 0;
	REQUIRE(StorExecutePrepared(prepared) == "<no error>");
	REQUIRE(stor_insert.begin_calls == 2);
	REQUIRE(stor_insert.finish_calls == 1);
	REQUIRE(stor_insert.state_destroyed == 2);

	duckdb_v2_prepared_statement_destroy(&prepared);
	REQUIRE(stor_insert.state_destroyed == 2);

	// The same through a C++ prepared statement.
	auto &con = *reinterpret_cast<duckdb::Connection *>(fx.conn);
	auto cpp_prepared = con.Prepare("INSERT INTO r.w.pairs SELECT i, i::VARCHAR FROM range(5000) r(i)");
	REQUIRE(!cpp_prepared->HasError());
	stor_insert.fail_append_call = stor_insert.append_calls + 2;
	auto failed = cpp_prepared->Execute();
	REQUIRE(failed->HasError());
	REQUIRE(StorContains(failed->GetError(), "the remote rejected the rows"));
	REQUIRE(stor_insert.begin_calls == 3);
	REQUIRE(stor_insert.finish_calls == 1);
	REQUIRE(stor_insert.state_destroyed == 3);

	stor_insert.fail_append_call = 0;
	REQUIRE(!cpp_prepared->Execute()->HasError());
	REQUIRE(stor_insert.finish_calls == 2);
	REQUIRE(stor_insert.state_destroyed == 4);
	cpp_prepared.reset();
	REQUIRE(stor_insert.state_destroyed == 4);
}

TEST_CASE("V2 storage extension: INSERT is read-only without insert callbacks", "[capi_v2][storage_extension]") {
	{
		EnvFixture fx;
		StorReset();
		StorRegister(fx);
		ExecSQL(fx.conn, "ATTACH 'writable' AS r (TYPE stor)");
		REQUIRE(
		    StorContains(StorErrorText(fx.conn, "INSERT INTO r.w.pairs VALUES (1, 'a')"),
		                 "Cannot modify \"r\": databases attached through a C API storage extension are read-only"));
	}
	EnvFixture fx;
	StorReset();
	stor_insert = StorInsertObserved();
	StorRegisterWritable(fx, false);
	ExecSQL(fx.conn, "ATTACH 'writable' AS r (TYPE stor)");
	ExecSQL(fx.conn, "ATTACH 'writable' AS ro (TYPE stor, READ_ONLY)");

	REQUIRE(
	    StorContains(StorErrorText(fx.conn, "INSERT INTO r.w.pairs VALUES (1, 'a') RETURNING k"), "Not implemented"));
	// ON CONFLICT binds as a MERGE INTO, which needs a unique constraint a remote table never declares.
	REQUIRE(StorContains(StorErrorText(fx.conn, "INSERT INTO r.w.pairs VALUES (1, 'a') ON CONFLICT DO NOTHING"),
	                     "UNIQUE/PRIMARY KEY"));
	REQUIRE(StorContains(StorErrorText(fx.conn, "INSERT INTO r.w.pairs VALUES (1, 'a') ON CONFLICT (k) DO NOTHING"),
	                     "UNIQUE/PRIMARY KEY"));
	REQUIRE(
	    StorContains(StorErrorText(fx.conn, "INSERT OR REPLACE INTO r.w.pairs VALUES (1, 'a')"), "UNIQUE/PRIMARY KEY"));
	// The engine's own check rejects writes to a READ_ONLY attach.
	REQUIRE(StorContains(StorErrorText(fx.conn, "INSERT INTO ro.w.pairs VALUES (1, 'a')"), "read-only mode"));
	for (auto sql : {"UPDATE r.w.pairs SET k = 1", "DELETE FROM r.w.pairs",
	                 "MERGE INTO r.w.pairs USING (SELECT 1 AS k, 'a' AS v) s ON pairs.k = s.k "
	                 "WHEN NOT MATCHED THEN INSERT VALUES (s.k, s.v)"}) {
		INFO(sql);
		REQUIRE(StorErrorText(fx.conn, sql) != "<no error>");
	}
	for (auto sql :
	     {"CREATE TABLE r.w.t (i INTEGER)", "CREATE TABLE r.w.t2 AS SELECT 1 AS i", "DROP TABLE r.w.pairs"}) {
		INFO(sql);
		REQUIRE(StorContains(StorErrorText(fx.conn, sql), "read-only"));
	}
	// Still readable afterwards.
	REQUIRE(StorQueryI64(fx.conn, "SELECT count(*) FROM r.w.pairs") == std::vector<int64_t> {0});
	REQUIRE(stor_insert.begin_calls == 0);
	REQUIRE(stor_insert.rows.empty());
}

TEST_CASE("V2 storage extension: insert registration", "[capi_v2][storage_extension]") {
	EnvFixture fx;
	auto storage = StorCreate(fx.factory);
	REQUIRE(duckdb_v2_storage_extension_set_insert(storage, StorInsertBegin, StorInsertAppend, nullptr, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_storage_extension_set_insert(storage, nullptr, StorInsertAppend, StorInsertFinish, nullptr) ==
	        DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_storage_extension_set_insert(nullptr, StorInsertBegin, StorInsertAppend, StorInsertFinish,
	                                               nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_storage_extension_set_delete(storage, nullptr, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	REQUIRE(duckdb_v2_storage_extension_set_delete(nullptr, StorDelete, nullptr) == DUCKDB_V2_ERROR_INPUT_INVALID);
	duckdb_v2_storage_extension_destroy(&storage);
}

namespace {

int stor_claimed_filters = 0;

void StorClaimBind(duckdb_v2_function_bind_info_handle, duckdb_v2_table_function_bind_info_handle result,
                   duckdb_v2_context_handle context, duckdb_v2_error_info_handle *err) {
	duckdb_v2_factory_handle factory = nullptr;
	duckdb_v2_context_get_factory(context, &factory, nullptr);
	auto bigint = MakeType(factory, DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT);
	auto name = Convert("a");
	duckdb_v2_table_function_bind_add_result_column(result, &name, bigint, err);
	duckdb_v2_logical_type_destroy(&bigint);
}

void StorClaimExec(duckdb_v2_table_function_exec_info_handle info, duckdb_v2_context_handle,
                   duckdb_v2_error_info_handle *err) {
	duckdb_v2_data_chunk_handle chunk = nullptr;
	duckdb_v2_table_function_exec_get_output_chunk(info, &chunk, err);
	duckdb_v2_vector_handle vec = nullptr;
	duckdb_v2_data_chunk_get_vector(chunk, 0, &vec, err);
	duckdb_v2_vector_set_size(vec, 0, err);
}

void StorClaimPushdown(duckdb_v2_table_function_filter_pushdown_info_handle info, duckdb_v2_context_handle,
                       duckdb_v2_error_info_handle *err) {
	idx_t count = 0;
	duckdb_v2_table_function_filter_pushdown_get_filter_count(info, &count, err);
	for (idx_t i = 0; i < count; i++) {
		if (duckdb_v2_table_function_filter_pushdown_accept(info, i, err) == DUCKDB_V2_ERROR_NONE) {
			stor_claimed_filters++;
		}
	}
}

void StorRegisterClaim(duckdb_v2_connection_handle conn) {
	duckdb_v2_table_function_handle function = nullptr;
	REQUIRE(duckdb_v2_table_function_create(FactoryOf(conn), &function, nullptr) == DUCKDB_V2_ERROR_NONE);
	auto name = Convert("stor_claim");
	REQUIRE(duckdb_v2_table_function_set_name(function, &name, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_table_function_set_bind_callback(function, StorClaimBind, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_table_function_set_exec_callback(function, StorClaimExec, nullptr) == DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_table_function_set_filter_pushdown_callback(function, StorClaimPushdown, nullptr) ==
	        DUCKDB_V2_ERROR_NONE);
	REQUIRE(duckdb_v2_connection_register_table_function(conn, function, nullptr) == DUCKDB_V2_ERROR_NONE);
	duckdb_v2_table_function_destroy(&function);
}

//! Attaches the writable remote as r, with shadow_triples, shadow_pairs and shadow_quoted filled in the local
//! database.
struct StorDeleteFixture : EnvFixture {
	explicit StorDeleteFixture(bool deletes = true) {
		StorReset();
		stor_insert = StorInsertObserved();
		stor_delete = StorDeleteObserved();
		auto &con = *reinterpret_cast<duckdb::Connection *>(conn);
		stor_delete.shadow = duckdb::make_uniq<duckdb::Connection>(*con.context->db);
		StorRegisterWritable(*this, deletes);
		ExecSQL(conn, "ATTACH 'writable' AS r (TYPE stor)");
		ExecSQL(conn, "CREATE TABLE shadow_triples AS SELECT * FROM (VALUES (1, 'x', 1), (1, NULL, 2), (2, 'y', 2), "
		              "(3, 'z', 3), (4, NULL, 4), (5, 'w', 5), (6, 'v', 6)) t(a, b, c)");
		ExecSQL(conn, "CREATE TABLE shadow_pairs AS SELECT * FROM (VALUES (1, 'a'), (2, 'b'), (3, 'c')) t(k, v)");
		ExecSQL(conn, "CREATE TABLE shadow_quoted AS SELECT * FROM (VALUES ('O''Brien', true), ('Smith', false), "
		              "('Jones', true)) "
		              "t(\"Order \"\"Id\"\"\", flag)");
	}
	~StorDeleteFixture() {
		stor_delete.shadow.reset();
	}

	std::vector<int64_t> ShadowA() {
		return StorQueryI64(conn, "SELECT a::BIGINT FROM shadow_triples ORDER BY a, c");
	}
};

} // namespace

TEST_CASE("V2 storage extension: DELETE pushes a simple predicate down", "[capi_v2][storage_extension]") {
	StorDeleteFixture fx;

	REQUIRE(StorQueryI64(fx.conn, "DELETE FROM r.W.Triples WHERE a = 1") == std::vector<int64_t> {2});
	REQUIRE(stor_delete.calls == 1);
	REQUIRE(stor_delete.predicates.back() == "(\"a\" = 1)");
	REQUIRE(stor_delete.schema_seen == "w");
	REQUIRE(stor_delete.table_seen == "triples");
	REQUIRE(stor_delete.catalog_data_seen == "remote:writable");
	REQUIRE(stor_delete.user_data_seen == "planted");
	REQUIRE(fx.ShadowA() == std::vector<int64_t> {2, 3, 4, 5, 6});

	REQUIRE(StorQueryI64(fx.conn, "DELETE FROM r.w.triples AS x WHERE x.a = 2 OR x.c = 3") == std::vector<int64_t> {2});
	REQUIRE(stor_delete.predicates.back() == "((\"a\" = 2) OR (\"c\" = 3))");
	REQUIRE(fx.ShadowA() == std::vector<int64_t> {4, 5, 6});

	REQUIRE(StorQueryI64(fx.conn, "DELETE FROM r.w.triples WHERE a IN (4, 5, 6) AND b IS NOT NULL") ==
	        std::vector<int64_t> {2});
	REQUIRE(stor_delete.predicates.back() == "((\"a\" IN (4, 5, 6)) AND (\"b\" IS NOT NULL))");
	REQUIRE(fx.ShadowA() == std::vector<int64_t> {4});
	REQUIRE(stor_delete.calls == 3);
}

TEST_CASE("V2 storage extension: DELETE maps the columns it references", "[capi_v2][storage_extension]") {
	StorDeleteFixture fx;
	REQUIRE(StorQueryI64(fx.conn, "DELETE FROM r.w.triples WHERE c = 2 AND b = 'y'") == std::vector<int64_t> {1});
	REQUIRE(stor_delete.predicates.back() == "((\"c\" = 2) AND (\"b\" = 'y'))");
	REQUIRE(StorQueryI64(fx.conn, "DELETE FROM r.w.triples WHERE c > a OR b IS NULL") == std::vector<int64_t> {2});
	REQUIRE(stor_delete.predicates.back() == "((\"c\" > \"a\") OR (\"b\" IS NULL))");
	REQUIRE(fx.ShadowA() == std::vector<int64_t> {1, 3, 5, 6});
}

TEST_CASE("V2 storage extension: DELETE passes IN lists of any length", "[capi_v2][storage_extension]") {
	StorDeleteFixture fx;
	REQUIRE(StorQueryI64(fx.conn, "DELETE FROM r.w.triples WHERE a IN (2, 3, 40, 50, 60, 70)") ==
	        std::vector<int64_t> {2});
	REQUIRE(stor_delete.predicates.back() == "(\"a\" IN (2, 3, 40, 50, 60, 70))");
	REQUIRE(fx.ShadowA() == std::vector<int64_t> {1, 1, 4, 5, 6});

	std::string long_in = "DELETE FROM r.w.triples WHERE a IN (";
	for (int i = 0; i < 300; i++) {
		long_in += std::to_string(i == 150 ? 5 : i == 299 ? 6 : 1000 + i) + (i < 299 ? ", " : ")");
	}
	REQUIRE(StorQueryI64(fx.conn, long_in.c_str()) == std::vector<int64_t> {2});
	REQUIRE(StorContains(stor_delete.predicates.back(), "(\"a\" IN (1000, 1001, "));
	REQUIRE(fx.ShadowA() == std::vector<int64_t> {1, 1, 4});

	REQUIRE(StorQueryI64(fx.conn, "DELETE FROM r.w.triples WHERE c NOT IN (1, 7, 8, 9, 10, 11)") ==
	        std::vector<int64_t> {2});
	REQUIRE(stor_delete.predicates.back() == "(NOT (\"c\" IN (1, 7, 8, 9, 10, 11)))");
	REQUIRE(fx.ShadowA() == std::vector<int64_t> {1});
}

TEST_CASE("V2 storage extension: a prepared DELETE renders each execution's values", "[capi_v2][storage_extension]") {
	StorDeleteFixture fx;
	ExecSQL(fx.conn, "INSERT INTO shadow_triples VALUES (7, 'q', 7), (8, 'r', 8), (9, 's', 9), (10, 't', 10)");

	auto &con = *reinterpret_cast<duckdb::Connection *>(fx.conn);
	auto changed = [](duckdb::unique_ptr<duckdb::QueryResult> result) {
		REQUIRE(!result->HasError());
		return result->FetchRaw()->GetValue(0, 0).GetValue<int64_t>();
	};
	auto prepared = con.Prepare("DELETE FROM r.w.triples WHERE a = ?");
	REQUIRE(!prepared->HasError());
	REQUIRE(changed(prepared->Execute(7)) == 1);
	REQUIRE(stor_delete.predicates.back() == "(\"a\" = 7)");
	REQUIRE(changed(prepared->Execute(8)) == 1);
	REQUIRE(stor_delete.predicates.back() == "(\"a\" = 8)");

	auto prepared_in = con.Prepare("DELETE FROM r.w.triples WHERE a IN (?, ?, ?, ?, ?, ?)");
	REQUIRE(!prepared_in->HasError());
	REQUIRE(changed(prepared_in->Execute(1, 100, 101, 102, 103, 104)) == 2);
	REQUIRE(stor_delete.predicates.back() == "(\"a\" IN (1, 100, 101, 102, 103, 104))");
	REQUIRE(changed(prepared_in->Execute(2, 3, 101, 102, 103, 104)) == 2);
	REQUIRE(stor_delete.predicates.back() == "(\"a\" IN (2, 3, 101, 102, 103, 104))");

	auto v2_execute = [&](duckdb_v2_prepared_statement_handle statement, std::vector<int32_t> values) {
		std::vector<duckdb_v2_value_handle> handles;
		for (auto v : values) {
			handles.push_back(MakeInt32Value(fx.factory, v));
		}
		duckdb_v2_result_handle result = nullptr;
		REQUIRE(duckdb_v2_prepared_statement_execute(statement, nullptr, handles.data(), handles.size(), &result,
		                                             nullptr) == DUCKDB_V2_ERROR_NONE);
		auto count = DrainChangedRows(result);
		duckdb_v2_result_destroy(&result);
		for (auto &handle : handles) {
			duckdb_v2_value_destroy(&handle);
		}
		return count;
	};
	auto v2_prepared = StorPrepare(fx.conn, "DELETE FROM r.w.triples WHERE a = ?");
	REQUIRE(v2_execute(v2_prepared, {9}) == 1);
	REQUIRE(stor_delete.predicates.back() == "(\"a\" = 9)");
	REQUIRE(v2_execute(v2_prepared, {4}) == 1);
	REQUIRE(stor_delete.predicates.back() == "(\"a\" = 4)");
	duckdb_v2_prepared_statement_destroy(&v2_prepared);
	auto v2_prepared_in = StorPrepare(fx.conn, "DELETE FROM r.w.triples WHERE a IN (?, ?, ?, ?, ?, ?)");
	REQUIRE(v2_execute(v2_prepared_in, {5, 200, 201, 202, 203, 204}) == 1);
	REQUIRE(stor_delete.predicates.back() == "(\"a\" IN (5, 200, 201, 202, 203, 204))");
	REQUIRE(v2_execute(v2_prepared_in, {6, 10, 201, 202, 203, 204}) == 2);
	REQUIRE(stor_delete.predicates.back() == "(\"a\" IN (6, 10, 201, 202, 203, 204))");
	duckdb_v2_prepared_statement_destroy(&v2_prepared_in);
	REQUIRE(fx.ShadowA().empty());
}

TEST_CASE("V2 storage extension: DELETE renders operators, constants and widening casts",
          "[capi_v2][storage_extension]") {
	StorDeleteFixture fx;

	REQUIRE(StorQueryI64(fx.conn, "DELETE FROM r.w.triples WHERE a BETWEEN 5 AND 6") == std::vector<int64_t> {2});
	REQUIRE(stor_delete.predicates.back() == "((\"a\" >= 5) AND (\"a\" <= 6))");
	REQUIRE(StorQueryI64(fx.conn, "DELETE FROM r.w.triples WHERE NOT (c <> 4) OR (b IS NULL AND c < 3)") ==
	        std::vector<int64_t> {2});
	REQUIRE(fx.ShadowA() == std::vector<int64_t> {1, 2, 3});
	// The column is widened to BIGINT to compare with a constant beyond INTEGER.
	REQUIRE(StorQueryI64(fx.conn, "DELETE FROM r.w.triples WHERE a = 3000000000 OR b = 'O''x'") ==
	        std::vector<int64_t> {0});
	REQUIRE(StorContains(stor_delete.predicates.back(), "(\"a\" = 3000000000)"));
	REQUIRE(StorQueryI64(fx.conn, "DELETE FROM r.w.triples WHERE a >= 1.5 AND a < 3") == std::vector<int64_t> {1});
	REQUIRE(fx.ShadowA() == std::vector<int64_t> {1, 3});
	REQUIRE(StorQueryI64(fx.conn, "DELETE FROM r.w.triples WHERE b = 'z'") == std::vector<int64_t> {1});
	REQUIRE(fx.ShadowA() == std::vector<int64_t> {1});

	// Constant expressions are evaluated; a bare boolean column is compared with TRUE.
	REQUIRE(StorQueryI64(fx.conn, "DELETE FROM r.w.triples WHERE a = 2 - 1 AND b = 'x' || ''") ==
	        std::vector<int64_t> {1});
	REQUIRE(stor_delete.predicates.back() == "((\"a\" = 1) AND (\"b\" = 'x'))");
	REQUIRE(StorQueryI64(fx.conn, "DELETE FROM r.w.quoted WHERE flag") == std::vector<int64_t> {2});
	REQUIRE(stor_delete.predicates.back() == "(\"flag\" = TRUE)");
}

TEST_CASE("V2 storage extension: DELETE renders whole floating-point constants as integers",
          "[capi_v2][storage_extension]") {
	StorDeleteFixture fx;
	ExecSQL(fx.conn, "CREATE TABLE shadow_amounts AS SELECT * FROM (VALUES (1, 1.0::DOUBLE), (2, 2.0), (3, 3.0), "
	                 "(4, 5.0), (5, 5.0), (6, 7.0), (7, 1.5)) t(id, amount)");
	auto shadow_ids = [&]() {
		return StorQueryI64(fx.conn, "SELECT id::BIGINT FROM shadow_amounts ORDER BY id");
	};

	for (auto sql :
	     {"DELETE FROM r.w.amounts WHERE amount = 1.5", "DELETE FROM r.w.amounts WHERE amount = 1e300",
	      "DELETE FROM r.w.amounts WHERE amount = 9007199254740994", "DELETE FROM r.w.amounts WHERE amount IN (1, 1.5)",
	      "DELETE FROM r.w.amounts WHERE amount = 'NaN'::DOUBLE",
	      "DELETE FROM r.w.amounts WHERE amount < 'inf'::DOUBLE"}) {
		INFO(sql);
		REQUIRE(StorContains(StorErrorText(fx.conn, sql), "Not implemented"));
	}
	REQUIRE(stor_delete.calls == 0);
	REQUIRE(shadow_ids() == std::vector<int64_t> {1, 2, 3, 4, 5, 6, 7});

	REQUIRE(StorQueryI64(fx.conn, "DELETE FROM r.w.amounts WHERE amount = 5") == std::vector<int64_t> {2});
	REQUIRE(stor_delete.predicates.back() == "(\"amount\" = 5)");
	REQUIRE(shadow_ids() == std::vector<int64_t> {1, 2, 3, 6, 7});
	REQUIRE(StorQueryI64(fx.conn, "DELETE FROM r.w.amounts WHERE amount IN (1, 2, 3)") == std::vector<int64_t> {3});
	REQUIRE(stor_delete.predicates.back() == "(\"amount\" IN (1, 2, 3))");
	REQUIRE(shadow_ids() == std::vector<int64_t> {6, 7});
	REQUIRE(StorQueryI64(fx.conn, "DELETE FROM r.w.amounts WHERE amount = 7.0") == std::vector<int64_t> {1});
	REQUIRE(stor_delete.predicates.back() == "(\"amount\" = 7)");
	REQUIRE(StorQueryI64(fx.conn, "DELETE FROM r.w.amounts WHERE amount = 5.0") == std::vector<int64_t> {0});
	REQUIRE(stor_delete.predicates.back() == "(\"amount\" = 5)");
	REQUIRE(StorQueryI64(fx.conn, "DELETE FROM r.w.amounts WHERE amount = -0.0") == std::vector<int64_t> {0});
	REQUIRE(stor_delete.predicates.back() == "(\"amount\" = 0)");
	REQUIRE(stor_delete.calls == 5);
	REQUIRE(shadow_ids() == std::vector<int64_t> {7});
}

TEST_CASE("V2 storage extension: DELETE without WHERE deletes everything", "[capi_v2][storage_extension]") {
	StorDeleteFixture fx;
	REQUIRE(StorQueryI64(fx.conn, "DELETE FROM r.w.pairs") == std::vector<int64_t> {3});
	REQUIRE(stor_delete.calls == 1);
	REQUIRE(stor_delete.predicates.back().empty());
	REQUIRE(StorQueryI64(fx.conn, "SELECT count(*) FROM shadow_pairs") == std::vector<int64_t> {0});
	// A condition that folds to true is no condition.
	REQUIRE(StorQueryI64(fx.conn, "DELETE FROM r.w.pairs WHERE 1 = 1") == std::vector<int64_t> {0});
	REQUIRE(stor_delete.predicates.back().empty());
	REQUIRE(stor_delete.calls == 2);
}

TEST_CASE("V2 storage extension: DELETE that can never match skips the callback", "[capi_v2][storage_extension]") {
	StorDeleteFixture fx;
	for (auto sql : {"DELETE FROM r.w.triples WHERE 1 = 0", "DELETE FROM r.w.triples WHERE NULL",
	                 "DELETE FROM r.w.triples WHERE a = 1 AND 1 = 0"}) {
		INFO(sql);
		REQUIRE(StorQueryI64(fx.conn, sql) == std::vector<int64_t> {0});
	}
	REQUIRE(stor_delete.calls == 0);
	// A true conjunct drops out.
	REQUIRE(StorQueryI64(fx.conn, "DELETE FROM r.w.triples WHERE a = 1 AND 2 > 1") == std::vector<int64_t> {2});
	REQUIRE(stor_delete.predicates.back() == "(\"a\" = 1)");
}

TEST_CASE("V2 storage extension: DELETE quotes identifiers and strings", "[capi_v2][storage_extension]") {
	StorDeleteFixture fx;
	REQUIRE(StorQueryI64(fx.conn, "DELETE FROM r.w.quoted WHERE \"Order \"\"Id\"\"\" = 'O''Brien'") ==
	        std::vector<int64_t> {1});
	REQUIRE(stor_delete.predicates.back() == "(\"Order \"\"Id\"\"\" = 'O''Brien')");
	REQUIRE(StorQueryI64(fx.conn, "DELETE FROM r.w.quoted WHERE flag = FALSE") == std::vector<int64_t> {1});
	REQUIRE(stor_delete.predicates.back() == "(\"flag\" = FALSE)");
	REQUIRE(StorQueryStrings(fx.conn, "SELECT \"Order \"\"Id\"\"\" FROM shadow_quoted") ==
	        std::vector<std::string> {"Jones"});
}

TEST_CASE("V2 storage extension: DELETE renders conditions a scan takes over", "[capi_v2][storage_extension]") {
	stor_files_path = duckdb::TestCreatePath("stor_files.parquet");
	StorDeleteFixture fx;
	auto copy = "COPY (SELECT * FROM (VALUES (1, 'x'), (2, 'y'), (3, 'z'), (4, NULL)) t(a, b)) TO '" + stor_files_path +
	            "' (FORMAT parquet)";
	ExecSQL(fx.conn, copy.c_str());
	ExecSQL(fx.conn,
	        "CREATE TABLE shadow_files AS SELECT * FROM (VALUES (1, 'x'), (2, 'y'), (3, 'z'), (4, NULL)) t(a, b)");

	REQUIRE(StorQueryI64(fx.conn, "DELETE FROM r.w.files WHERE a = 2") == std::vector<int64_t> {1});
	REQUIRE(stor_delete.predicates.back() == "(\"a\" = 2)");
	REQUIRE(StorQueryI64(fx.conn, "DELETE FROM r.w.files WHERE a >= 3 AND b IS NOT NULL") == std::vector<int64_t> {1});
	REQUIRE(stor_delete.predicates.back() == "((\"a\" >= 3) AND (\"b\" IS NOT NULL))");
	REQUIRE(StorQueryI64(fx.conn, "DELETE FROM r.w.files WHERE a NOT IN (1, 4)") == std::vector<int64_t> {0});
	REQUIRE(stor_delete.predicates.back() == "(NOT (\"a\" IN (1, 4)))");
	// Not narrowed by the file's statistics, which hold no 'q'.
	REQUIRE(StorQueryI64(fx.conn, "DELETE FROM r.w.files WHERE b = 'q' OR a = 1") == std::vector<int64_t> {1});
	REQUIRE(stor_delete.predicates.back() == "((\"b\" = 'q') OR (\"a\" = 1))");
	REQUIRE(StorQueryI64(fx.conn, "DELETE FROM r.w.files WHERE a IN (1, 4) OR b = 'y'") == std::vector<int64_t> {1});
	REQUIRE(StorQueryI64(fx.conn, "SELECT count(*) FROM shadow_files") == std::vector<int64_t> {0});
	stor_files_path.clear();
}

TEST_CASE("V2 storage extension: DELETE keeps conditions a scan's filter pushdown took over",
          "[capi_v2][storage_extension]") {
	StorDeleteFixture fx;
	StorRegisterClaim(fx.conn);
	ExecSQL(fx.conn, "CREATE TABLE shadow_claimed AS SELECT * FROM (VALUES (1), (2), (1), (3)) t(a)");
	// The scan takes the filter over when queried.
	stor_claimed_filters = 0;
	REQUIRE(StorQueryI64(fx.conn, "SELECT count(*) FROM r.w.claimed WHERE a = 1") == std::vector<int64_t> {0});
	REQUIRE(stor_claimed_filters > 0);

	stor_claimed_filters = 0;
	REQUIRE(StorQueryI64(fx.conn, "DELETE FROM r.w.claimed WHERE a = 1") == std::vector<int64_t> {2});
	REQUIRE(stor_claimed_filters > 0);
	REQUIRE(stor_delete.predicates.back() == "(\"a\" = 1)");
	REQUIRE(StorQueryI64(fx.conn, "DELETE FROM r.w.claimed WHERE a >= 2 AND a < 3") == std::vector<int64_t> {1});
	REQUIRE(stor_delete.predicates.back() == "((\"a\" >= 2) AND (\"a\" < 3))");
	REQUIRE(StorQueryI64(fx.conn, "SELECT a::BIGINT FROM shadow_claimed") == std::vector<int64_t> {3});
}

TEST_CASE("V2 storage extension: DELETE rejects what it cannot push down", "[capi_v2][storage_extension]") {
	StorDeleteFixture fx;

	for (auto sql :
	     {"DELETE FROM r.w.triples WHERE a IN (SELECT 1)", "DELETE FROM r.w.triples WHERE a = 1 OR a IN (SELECT 1)",
	      "DELETE FROM r.w.triples USING r.w.pairs WHERE triples.a = pairs.k",
	      "DELETE FROM r.w.triples USING r.w.pairs", "DELETE FROM r.w.triples WHERE lower(b) = 'x'",
	      "DELETE FROM r.w.triples WHERE b = DATE '2020-01-01'", "DELETE FROM r.w.triples WHERE a = 1.5::DOUBLE",
	      "DELETE FROM r.w.triples WHERE a = 1 RETURNING a", "DELETE FROM r.w.triples WHERE a = 1 OR NULL",
	      "DELETE FROM r.w.triples WHERE b = chr(0)", "DELETE FROM r.w.triples WHERE a IS DISTINCT FROM 1"}) {
		INFO(sql);
		REQUIRE(StorContains(StorErrorText(fx.conn, sql), "Not implemented"));
	}
	REQUIRE(StorContains(StorErrorText(fx.conn, "DELETE FROM r.w.triples WHERE lower(b) = 'x'"),
	                     "supports only a WHERE clause of comparisons"));
	REQUIRE(stor_delete.calls == 0);
	REQUIRE(fx.ShadowA() == std::vector<int64_t> {1, 1, 2, 3, 4, 5, 6});
	// UPDATE stays unsupported.
	REQUIRE(StorContains(StorErrorText(fx.conn, "UPDATE r.w.triples SET a = 1"), "Can only update base table"));
	REQUIRE(stor_delete.calls == 0);
}

TEST_CASE("V2 storage extension: DELETE is read-only without a delete callback", "[capi_v2][storage_extension]") {
	StorDeleteFixture fx(false);
	for (auto sql : {"DELETE FROM r.w.triples", "DELETE FROM r.w.triples WHERE a = 1"}) {
		INFO(sql);
		REQUIRE(
		    StorContains(StorErrorText(fx.conn, sql),
		                 "Cannot modify \"r\": databases attached through a C API storage extension are read-only"));
	}
	REQUIRE(fx.ShadowA().size() == 7);

	StorDeleteFixture with_delete;
	ExecSQL(with_delete.conn, "ATTACH 'writable' AS ro (TYPE stor, READ_ONLY)");
	REQUIRE(StorContains(StorErrorText(with_delete.conn, "DELETE FROM ro.w.triples WHERE a = 1"), "read-only mode"));
	REQUIRE(stor_delete.calls == 0);
}

} // namespace test_capi_v2

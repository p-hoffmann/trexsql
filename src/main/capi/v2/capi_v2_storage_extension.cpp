#include "duckdb/main/capi_v2/capi_v2_internal.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/catalog/similar_catalog_entry.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/execution/physical_operator.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/keyword_helper.hpp"
#include "duckdb/parser/parsed_data/attach_info.hpp"
#include "duckdb/parser/parsed_data/create_schema_info.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression/bound_between_expression.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/operator/logical_delete.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_insert.hpp"
#include "duckdb/storage/database_size.hpp"
#include "duckdb/storage/storage_extension.hpp"
#include "duckdb/storage/table_storage_info.hpp"
#include "duckdb/transaction/meta_transaction.hpp"
#include "duckdb/transaction/transaction.hpp"
#include "duckdb/transaction/transaction_manager.hpp"

#include <atomic>
#include <cmath>

namespace duckdb::capiv2 {

//----------------------------------------------------------------------------------------------------------------------
// Callback payloads
//----------------------------------------------------------------------------------------------------------------------

struct CV2StorageCallbacks {
	duckdb_v2_storage_attach_callback_fn attach = nullptr;
	duckdb_v2_storage_list_callback_fn list_schemas = nullptr;
	duckdb_v2_storage_list_callback_fn list_tables = nullptr;
	duckdb_v2_storage_bind_callback_fn bind_table = nullptr;
	//! Set together or not at all.
	duckdb_v2_storage_insert_begin_callback_fn insert_begin = nullptr;
	duckdb_v2_storage_insert_append_callback_fn insert_append = nullptr;
	duckdb_v2_storage_insert_finish_callback_fn insert_finish = nullptr;
	duckdb_v2_storage_delete_callback_fn delete_rows = nullptr;
	shared_ptr<CV2UserData> user_data;

	void *UserData() const {
		return user_data ? user_data->GetData() : nullptr;
	}

	bool CanInsert() const {
		return insert_begin != nullptr;
	}

	bool CanDelete() const {
		return delete_rows != nullptr;
	}
};

class CV2StorageAttachInfo {
public:
	const CV2StorageCallbacks &callbacks;
	Identifier name;
	string path;
	vector<std::pair<Identifier, Value>> options;

	shared_ptr<CV2UserData> out_catalog_data;
	optional<Identifier> out_default_schema;

	explicit CV2StorageAttachInfo(const CV2StorageCallbacks &callbacks) : callbacks(callbacks) {
	}
};

class CV2StorageListInfo {
public:
	const CV2StorageCallbacks &callbacks;
	void *catalog_data;
	//! Unset when listing schemas.
	optional<Identifier> schema;

	vector<Identifier> out_names;
	identifier_set_t seen;

	CV2StorageListInfo(const CV2StorageCallbacks &callbacks, void *catalog_data)
	    : callbacks(callbacks), catalog_data(catalog_data) {
	}
};

class CV2StorageBindInfo {
public:
	const CV2StorageCallbacks &callbacks;
	void *catalog_data;
	Identifier schema;
	Identifier table;

	bool has_function = false;
	QualifiedName out_function_name;
	vector<Value> out_arguments;
	vector<std::pair<Identifier, Value>> out_named_arguments;
	ColumnList out_columns;

	CV2StorageBindInfo(const CV2StorageCallbacks &callbacks, void *catalog_data, Identifier schema, Identifier table)
	    : callbacks(callbacks), catalog_data(catalog_data), schema(std::move(schema)), table(std::move(table)) {
	}

	void RequireFunction(const char *function_name) const {
		if (!has_function) {
			throw InvalidInputException("%s requires duckdb_v2_storage_bind_info_set_function_name to be called first.",
			                            function_name);
		}
	}
};

//! The state an extension keeps for one INSERT statement. Shared with the query, which releases it when it ends, so
//! the release does not wait for the physical plan that owns the sink state to be destroyed.
struct CV2StorageInsertState {
	unique_ptr<CV2UserData> data;
};

class CV2StorageInsertQueryState final : public ClientContextState {
public:
	static constexpr const char *KEY = "capi_v2_storage_insert";

	void Track(shared_ptr<CV2StorageInsertState> state) {
		lock_guard<mutex> guard(lock);
		states.push_back(std::move(state));
	}

	//! Runs after the query's tasks were cancelled, so no insert callback is running.
	void QueryEnd(ClientContext &context) override {
		vector<shared_ptr<CV2StorageInsertState>> ended;
		{
			lock_guard<mutex> guard(lock);
			std::swap(ended, states);
		}
		for (auto &state : ended) {
			state->data.reset();
		}
	}

private:
	mutex lock;
	vector<shared_ptr<CV2StorageInsertState>> states;
};

//! One INSERT statement, shared by all of its callbacks.
class CV2StorageInsertInfo {
public:
	shared_ptr<CV2StorageCallbacks> callbacks;
	void *catalog_data;
	Identifier schema;
	Identifier table;
	vector<Identifier> column_names;
	vector<LogicalType> column_types;

	shared_ptr<CV2StorageInsertState> state = make_shared_ptr<CV2StorageInsertState>();

	CV2StorageInsertInfo(shared_ptr<CV2StorageCallbacks> callbacks, void *catalog_data, Identifier schema,
	                     Identifier table)
	    : callbacks(std::move(callbacks)), catalog_data(catalog_data), schema(std::move(schema)),
	      table(std::move(table)) {
	}

	idx_t CheckColumnIndex(idx_t index) const {
		if (index >= column_types.size()) {
			throw InvalidInputException("Column index %llu is out of range: the table has %llu columns.", index,
			                            column_types.size());
		}
		return index;
	}
};

//! One execution of a DELETE statement.
class CV2StorageDeleteInfo {
public:
	shared_ptr<CV2StorageCallbacks> callbacks;
	void *catalog_data;
	Identifier schema;
	Identifier table;
	string predicate;

	idx_t out_row_count = 0;

	CV2StorageDeleteInfo(shared_ptr<CV2StorageCallbacks> callbacks, void *catalog_data, Identifier schema,
	                     Identifier table, string predicate)
	    : callbacks(std::move(callbacks)), catalog_data(catalog_data), schema(std::move(schema)),
	      table(std::move(table)), predicate(std::move(predicate)) {
	}
};

static auto Convert(duckdb_v2_storage_attach_info_handle info) -> CV2StorageAttachInfo * {
	return reinterpret_cast<CV2StorageAttachInfo *>(info);
}
static auto Convert(CV2StorageAttachInfo *info) -> duckdb_v2_storage_attach_info_handle {
	return reinterpret_cast<duckdb_v2_storage_attach_info_handle>(info);
}
static auto Convert(duckdb_v2_storage_list_info_handle info) -> CV2StorageListInfo * {
	return reinterpret_cast<CV2StorageListInfo *>(info);
}
static auto Convert(CV2StorageListInfo *info) -> duckdb_v2_storage_list_info_handle {
	return reinterpret_cast<duckdb_v2_storage_list_info_handle>(info);
}
static auto Convert(duckdb_v2_storage_bind_info_handle info) -> CV2StorageBindInfo * {
	return reinterpret_cast<CV2StorageBindInfo *>(info);
}
static auto Convert(CV2StorageBindInfo *info) -> duckdb_v2_storage_bind_info_handle {
	return reinterpret_cast<duckdb_v2_storage_bind_info_handle>(info);
}
static auto Convert(duckdb_v2_storage_insert_info_handle info) -> CV2StorageInsertInfo * {
	return reinterpret_cast<CV2StorageInsertInfo *>(info);
}
static auto Convert(CV2StorageInsertInfo *info) -> duckdb_v2_storage_insert_info_handle {
	return reinterpret_cast<duckdb_v2_storage_insert_info_handle>(info);
}
static auto Convert(duckdb_v2_storage_delete_info_handle info) -> CV2StorageDeleteInfo * {
	return reinterpret_cast<CV2StorageDeleteInfo *>(info);
}
static auto Convert(CV2StorageDeleteInfo *info) -> duckdb_v2_storage_delete_info_handle {
	return reinterpret_cast<duckdb_v2_storage_delete_info_handle>(info);
}

static std::atomic<int64_t> storage_clock_offset_ns {0};

std::chrono::steady_clock::time_point StorageClockNow() {
	return std::chrono::steady_clock::now() + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
	                                              std::chrono::nanoseconds(storage_clock_offset_ns.load()));
}

void StorageClockAdvance(std::chrono::steady_clock::duration by) {
	if (by <= std::chrono::steady_clock::duration::zero()) {
		return;
	}
	storage_clock_offset_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(by).count();
}

template <class INFO, class CALLBACK>
static void InvokeStorageCallback(CALLBACK callback, INFO &info, ClientContext &context) {
	CV2ErrorInfo err = {};
	auto err_ptr = Convert(&err);
	CV2CallbackContext callback_context(context);
	callback(Convert(&info), Convert(&callback_context), &err_ptr);
	if (err.HasError()) {
		err.ThrowAsException();
	}
}

//----------------------------------------------------------------------------------------------------------------------
// Catalog
//----------------------------------------------------------------------------------------------------------------------

class CV2StorageCatalog;
class CV2StorageSchemaEntry;

[[noreturn]] static void ThrowReadOnly(const Identifier &catalog_name) {
	throw BinderException("Cannot modify \"%s\": databases attached through a C API storage extension are read-only",
	                      catalog_name.GetIdentifierName());
}

//! The table function call that reads a table, bound once to learn the columns and again for every scan.
struct CV2BoundScan {
	TableFunction function;
	unique_ptr<FunctionData> bind_data;
	vector<LogicalType> types;
	vector<Identifier> names;
};

class CV2StorageTableEntry final : public TableCatalogEntry {
public:
	CV2StorageTableEntry(Catalog &catalog, SchemaCatalogEntry &schema, CreateTableInfo &info,
	                     CV2StorageBindInfo bound_call)
	    : TableCatalogEntry(catalog, schema, info), columns(std::move(info.columns)), call(std::move(bound_call)) {
	}

	const ColumnList &GetColumns() const override {
		return columns;
	}

	unique_ptr<BaseStatistics> GetStatistics(ClientContext &context, column_t column_id) override {
		return nullptr;
	}

	TableFunction GetScanFunction(ClientContext &context, unique_ptr<FunctionData> &bind_data) override {
		auto scan = TakePendingScan(context);
		if (!scan) {
			scan = make_uniq<CV2BoundScan>(BindScan(context, call));
		}
		CheckColumns(*scan);
		bind_data = std::move(scan->bind_data);
		return std::move(scan->function);
	}

	TableStorageInfo GetStorageInfo(ClientContext &context) override {
		return TableStorageInfo();
	}

	//! No rowid: a remote table has none, and the scan function may not support projection pushdown.
	virtual_column_map_t GetVirtualColumns() const override {
		return virtual_column_map_t();
	}

	vector<column_t> GetRowIdColumns() const override {
		return vector<column_t>();
	}

	//! Binds the call outside of any query, returning what the scan of `call` produces.
	static CV2BoundScan BindScan(ClientContext &context, const CV2StorageBindInfo &call) {
		vector<unique_ptr<ParsedExpression>> children;
		for (auto &argument : call.out_arguments) {
			children.push_back(ConstantExpression::FromValue(argument));
		}
		for (auto &named_argument : call.out_named_arguments) {
			// The binder recovers a named argument's name from the expression alias.
			auto child = ConstantExpression::FromValue(named_argument.second);
			child->SetAlias(named_argument.first);
			children.push_back(std::move(child));
		}
		TableFunctionRef ref;
		ref.function = make_uniq<FunctionExpression>(call.out_function_name, std::move(children));

		auto binder = Binder::CreateBinder(context);
		auto bound = binder->Bind(static_cast<TableRef &>(ref));
		if (!bound.plan || bound.plan->type != LogicalOperatorType::LOGICAL_GET || !bound.plan->children.empty()) {
			throw BinderException("Table \"%s\".\"%s\": storage extension scan function \"%s\" must be a plain table "
			                      "function, not a macro or a function that rewrites itself into a query",
			                      call.schema.GetIdentifierName(), call.table.GetIdentifierName(),
			                      call.out_function_name.ToString());
		}
		auto &get = bound.plan->Cast<LogicalGet>();
		if (get.function.in_out_function) {
			throw BinderException("Table \"%s\".\"%s\": storage extension scan function \"%s\" must be a plain table "
			                      "function, not a table in-out function",
			                      call.schema.GetIdentifierName(), call.table.GetIdentifierName(),
			                      call.out_function_name.ToString());
		}
		CV2BoundScan result;
		result.function = *get.function.GetDefinition();
		result.bind_data = std::move(get.bind_data);
		result.types = get.returned_types;
		result.names = get.names;
		return result;
	}

	//! Hands a scan bound while looking the table up to the scan of the same query, so it is bound once.
	void SetPendingScan(ClientContext &context, unique_ptr<CV2BoundScan> scan) {
		lock_guard<mutex> guard(pending_lock);
		pending_scan = std::move(scan);
		pending_context = &context;
		pending_query = MetaTransaction::Get(context).GetActiveQuery();
	}

private:
	unique_ptr<CV2BoundScan> TakePendingScan(ClientContext &context) {
		lock_guard<mutex> guard(pending_lock);
		auto scan = std::move(pending_scan);
		bool same_query =
		    pending_context == &context && pending_query == MetaTransaction::Get(context).GetActiveQuery();
		pending_context = nullptr;
		return same_query ? std::move(scan) : nullptr;
	}

	void CheckColumns(const CV2BoundScan &scan) const {
		auto &columns = GetColumns();
		if (columns.LogicalColumnCount() != scan.types.size()) {
			throw BinderException("Table \"%s\": scan function \"%s\" now returns %llu columns, but the table has %llu",
			                      name.GetIdentifierName(), call.out_function_name.ToString(), scan.types.size(),
			                      columns.LogicalColumnCount());
		}
		idx_t i = 0;
		for (auto &column : columns.Logical()) {
			if (column.Type() != scan.types[i]) {
				throw BinderException(
				    "Table \"%s\": column \"%s\" is declared as %s, but scan function \"%s\" returns %s",
				    name.GetIdentifierName(), column.Name().GetIdentifierName(), column.Type().ToString(),
				    call.out_function_name.ToString(), scan.types[i].ToString());
			}
			i++;
		}
	}

	ColumnList columns;
	CV2StorageBindInfo call;
	mutex pending_lock;
	unique_ptr<CV2BoundScan> pending_scan;
	optional_ptr<ClientContext> pending_context;
	transaction_t pending_query = 0;
};

//----------------------------------------------------------------------------------------------------------------------
// INSERT
//----------------------------------------------------------------------------------------------------------------------

class CV2StorageInsertGlobalState final : public GlobalSinkState {
public:
	explicit CV2StorageInsertGlobalState(CV2StorageInsertInfo info) : info(std::move(info)) {
	}

	CV2StorageInsertInfo info;
	idx_t inserted_count = 0;
};

//! Hands the rows of one INSERT to the extension: begin when execution starts, append per chunk, finish once all rows
//! were appended. The input arrives in table column order, with the table's column types.
class CV2StorageInsert final : public PhysicalOperator {
public:
	CV2StorageInsert(PhysicalPlan &physical_plan, vector<LogicalType> types, TableCatalogEntry &table,
	                 shared_ptr<CV2StorageCallbacks> callbacks, void *catalog_data, idx_t estimated_cardinality)
	    : PhysicalOperator(physical_plan, PhysicalOperatorType::EXTENSION, std::move(types), estimated_cardinality),
	      table(table), callbacks(std::move(callbacks)), catalog_data(catalog_data) {
	}

	string GetName() const override {
		return "STORAGE_EXTENSION_INSERT";
	}

	InsertionOrderPreservingMap<string> ParamsToString() const override {
		InsertionOrderPreservingMap<string> result;
		result["Table"] = table.name.GetIdentifierName();
		return result;
	}

	unique_ptr<GlobalSinkState> GetGlobalSinkState(ClientContext &context) const override {
		CV2StorageInsertInfo info(callbacks, catalog_data, table.ParentSchema().name, table.name);
		for (auto &column : table.GetColumns().Physical()) {
			info.column_names.push_back(column.Name());
			info.column_types.push_back(column.Type());
		}
		context.registered_state->GetOrCreate<CV2StorageInsertQueryState>(CV2StorageInsertQueryState::KEY)
		    ->Track(info.state);
		auto result = make_uniq<CV2StorageInsertGlobalState>(std::move(info));
		InvokeStorageCallback(callbacks->insert_begin, result->info, context);
		return std::move(result);
	}

	SinkResultType Sink(ExecutionContext &context, DataChunk &chunk, OperatorSinkInput &input) const override {
		auto &gstate = input.global_state.Cast<CV2StorageInsertGlobalState>();
		CV2ErrorInfo err = {};
		auto err_ptr = Convert(&err);
		CV2CallbackContext callback_context(context.client);
		auto row_count = chunk.size();
		callbacks->insert_append(Convert(&gstate.info), Convert(&chunk), Convert(&callback_context), &err_ptr);
		if (err.HasError()) {
			err.ThrowAsException();
		}
		gstate.inserted_count += row_count;
		return SinkResultType::NEED_MORE_INPUT;
	}

	SinkFinalizeType Finalize(Pipeline &pipeline, Event &event, ClientContext &context,
	                          OperatorSinkFinalizeInput &input) const override {
		auto &gstate = input.global_state.Cast<CV2StorageInsertGlobalState>();
		InvokeStorageCallback(callbacks->insert_finish, gstate.info, context);
		gstate.info.state->data.reset();
		return SinkFinalizeType::READY;
	}

	SourceResultType GetDataInternal(ExecutionContext &context, DataChunk &chunk,
	                                 OperatorSourceInput &input) const override {
		auto &gstate = sink_state->Cast<CV2StorageInsertGlobalState>();
		chunk.SetCardinality(1);
		chunk.SetValue(0, 0, Value::BIGINT(NumericCast<int64_t>(gstate.inserted_count)));
		return SourceResultType::FINISHED;
	}

	bool IsSource() const override {
		return true;
	}

	bool IsSink() const override {
		return true;
	}

	bool ParallelSink() const override {
		return false;
	}

private:
	TableCatalogEntry &table;
	shared_ptr<CV2StorageCallbacks> callbacks;
	void *catalog_data;
};

//----------------------------------------------------------------------------------------------------------------------
// DELETE
//----------------------------------------------------------------------------------------------------------------------

//! True when casting `source` to `target` keeps every value, so the remote may compare without the cast.
static bool IsNumericWidening(const LogicalType &source, const LogicalType &target) {
	if (source.IsIntegral() && target.IsIntegral()) {
		auto source_size = GetTypeIdSize(source.InternalType());
		auto target_size = GetTypeIdSize(target.InternalType());
		if (source.IsSigned() == target.IsSigned()) {
			return target_size >= source_size;
		}
		return source.IsUnsigned() && target_size > source_size;
	}
	if (target.id() != LogicalTypeId::DECIMAL || !(source.IsIntegral() || source.id() == LogicalTypeId::DECIMAL)) {
		return false;
	}
	uint8_t source_width, source_scale, target_width, target_scale;
	if (!source.GetDecimalProperties(source_width, source_scale) ||
	    !target.GetDecimalProperties(target_width, target_scale)) {
		return false;
	}
	return target_scale >= source_scale && target_width - target_scale >= source_width - source_scale;
}

[[noreturn]] static void ThrowDeleteUnsupported(const TableCatalogEntry &table) {
	throw NotImplementedException("DELETE on \"%s\" supports only a WHERE clause of comparisons, IN lists and IS [NOT] "
	                              "NULL on the table's own columns, combined with AND, OR and NOT",
	                              table.name.GetIdentifierName());
}

//! Renders the WHERE condition of a DELETE (LogicalDelete::pushdown_condition) as SQL over the table's columns,
//! following the grammar documented for duckdb_v2_storage_delete_info_get_predicate. Throws when a part of it cannot
//! be rendered.
class CV2DeletePredicate {
public:
	CV2DeletePredicate(ClientContext &context, const TableCatalogEntry &table) : context(context), table(table) {
	}

	//! False when the condition can never be true, so no row is to be deleted. `predicate` is empty when every row is.
	bool Render(const Expression &condition, string &predicate) const {
		vector<reference<const Expression>> conjuncts;
		Flatten(condition, ExpressionType::CONJUNCTION_AND, conjuncts);
		vector<string> parts;
		for (auto &conjunct : conjuncts) {
			if (conjunct.get().IsFoldable()) {
				// The row passes the WHERE only if every conjunct is true.
				auto value = Evaluate(conjunct);
				if (value.IsNull() || !BooleanValue::Get(value)) {
					return false;
				}
				continue;
			}
			parts.push_back(Condition(conjunct));
		}
		if (parts.size() == 1) {
			predicate = std::move(parts[0]);
		} else if (!parts.empty()) {
			predicate = "(" + StringUtil::Join(parts, " AND ") + ")";
		}
		return true;
	}

private:
	[[noreturn]] void Unsupported() const {
		ThrowDeleteUnsupported(table);
	}

	static void Flatten(const Expression &expr, ExpressionType type, vector<reference<const Expression>> &result) {
		if (expr.GetExpressionType() != type) {
			result.push_back(expr);
			return;
		}
		ExpressionIterator::EnumerateChildren(expr, [&](const Expression &child) { Flatten(child, type, result); });
	}

	static vector<reference<const Expression>> Children(const Expression &expr) {
		vector<reference<const Expression>> result;
		ExpressionIterator::EnumerateChildren(expr, [&](const Expression &child) { result.push_back(child); });
		return result;
	}

	Value Evaluate(const Expression &expr) const {
		return ExpressionExecutor::EvaluateScalar(context, expr);
	}

	string Condition(const Expression &expr) const {
		auto type = expr.GetExpressionType();
		switch (type) {
		case ExpressionType::CONJUNCTION_AND:
		case ExpressionType::CONJUNCTION_OR: {
			vector<reference<const Expression>> children;
			Flatten(expr, type, children);
			vector<string> parts;
			for (auto &child : children) {
				parts.push_back(Condition(child));
			}
			return "(" + StringUtil::Join(parts, type == ExpressionType::CONJUNCTION_AND ? " AND " : " OR ") + ")";
		}
		case ExpressionType::OPERATOR_NOT: {
			auto children = Children(expr);
			if (children.size() != 1) {
				Unsupported();
			}
			return "(NOT " + Condition(children[0]) + ")";
		}
		case ExpressionType::OPERATOR_IS_NULL:
		case ExpressionType::OPERATOR_IS_NOT_NULL: {
			auto children = Children(expr);
			if (children.size() != 1) {
				Unsupported();
			}
			auto suffix = type == ExpressionType::OPERATOR_IS_NULL ? " IS NULL)" : " IS NOT NULL)";
			return "(" + Operand(children[0]) + suffix;
		}
		case ExpressionType::COMPARE_IN: {
			auto children = Children(expr);
			if (children.size() < 2) {
				Unsupported();
			}
			vector<string> values;
			for (idx_t i = 1; i < children.size(); i++) {
				values.push_back(Operand(children[i]));
			}
			return "(" + Operand(children[0]) + " IN (" + StringUtil::Join(values, ", ") + "))";
		}
		case ExpressionType::COMPARE_EQUAL:
		case ExpressionType::COMPARE_NOTEQUAL:
		case ExpressionType::COMPARE_LESSTHAN:
		case ExpressionType::COMPARE_LESSTHANOREQUALTO:
		case ExpressionType::COMPARE_GREATERTHAN:
		case ExpressionType::COMPARE_GREATERTHANOREQUALTO: {
			if (expr.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
				Unsupported();
			}
			auto &comparison = expr.Cast<BoundFunctionExpression>();
			return Comparison(BoundComparisonExpression::Left(comparison), type,
			                  BoundComparisonExpression::Right(comparison));
		}
		case ExpressionType::COMPARE_BETWEEN: {
			if (expr.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
				Unsupported();
			}
			auto &between = expr.Cast<BoundFunctionExpression>();
			if (!BoundBetweenExpression::HasValidBindData(between)) {
				Unsupported();
			}
			auto &input = BoundBetweenExpression::Input(between);
			return "(" +
			       Comparison(input, BoundBetweenExpression::LowerComparisonType(between),
			                  BoundBetweenExpression::LowerBound(between)) +
			       " AND " +
			       Comparison(input, BoundBetweenExpression::UpperComparisonType(between),
			                  BoundBetweenExpression::UpperBound(between)) +
			       ")";
		}
		case ExpressionType::BOUND_REF:
			if (expr.GetReturnType().id() == LogicalTypeId::BOOLEAN) {
				return "(" + Operand(expr) + " = TRUE)";
			}
			Unsupported();
		default:
			Unsupported();
		}
	}

	string Comparison(const Expression &left, ExpressionType type, const Expression &right) const {
		string op;
		switch (type) {
		case ExpressionType::COMPARE_EQUAL:
			op = "=";
			break;
		case ExpressionType::COMPARE_NOTEQUAL:
			op = "<>";
			break;
		case ExpressionType::COMPARE_LESSTHAN:
			op = "<";
			break;
		case ExpressionType::COMPARE_LESSTHANOREQUALTO:
			op = "<=";
			break;
		case ExpressionType::COMPARE_GREATERTHAN:
			op = ">";
			break;
		case ExpressionType::COMPARE_GREATERTHANOREQUALTO:
			op = ">=";
			break;
		default:
			Unsupported();
		}
		return "(" + Operand(left) + " " + op + " " + Operand(right) + ")";
	}

	string Operand(const Expression &expr) const {
		if (expr.GetExpressionClass() == ExpressionClass::BOUND_REF) {
			auto index = expr.Cast<BoundReferenceExpression>().Index();
			if (index >= table.GetColumns().LogicalColumnCount()) {
				Unsupported();
			}
			return Quote(table.GetColumn(LogicalIndex(index)).Name().GetIdentifierName(), '"');
		}
		if (expr.IsFoldable()) {
			return Literal(Evaluate(expr));
		}
		if (BoundCastExpression::IsCast(expr)) {
			auto &cast = expr.Cast<BoundFunctionExpression>();
			if (!BoundCastExpression::IsTryCast(cast) &&
			    IsNumericWidening(BoundCastExpression::SourceType(cast), BoundCastExpression::TargetType(cast))) {
				return Operand(BoundCastExpression::Child(cast));
			}
		}
		Unsupported();
	}

	string Literal(const Value &value) const {
		if (value.IsNull()) {
			return "NULL";
		}
		auto &type = value.type();
		if (type.id() == LogicalTypeId::BOOLEAN) {
			return BooleanValue::Get(value) ? "TRUE" : "FALSE";
		}
		if (type.IsIntegral() || type.id() == LogicalTypeId::DECIMAL) {
			return value.ToString();
		}
		if (type.id() == LogicalTypeId::VARCHAR) {
			return Quote(StringValue::Get(value), '\'');
		}
		if (type.id() == LogicalTypeId::FLOAT || type.id() == LogicalTypeId::DOUBLE) {
			// Whole numbers up to 2^53 are exact in a DOUBLE; any other value would depend on how the remote reads it.
			auto number = type.id() == LogicalTypeId::FLOAT ? static_cast<double>(FloatValue::Get(value))
			                                                : DoubleValue::Get(value);
			if (std::isfinite(number) && std::trunc(number) == number && std::fabs(number) <= 9007199254740992.0) {
				return Value::BIGINT(static_cast<int64_t>(number)).ToString();
			}
		}
		Unsupported();
	}

	//! A NUL would cut the predicate short for an extension that reads it as a C string.
	string Quote(const string &text, char quote) const {
		if (text.find('\0') != string::npos) {
			Unsupported();
		}
		return KeywordHelper::WriteQuotedAndEscaped(text, quote);
	}

	ClientContext &context;
	const TableCatalogEntry &table;
};

//! Hands one DELETE to the extension: invokes the delete callback once with the rendered predicate, or reports no
//! deleted rows without invoking it when the condition can never be true.
class CV2StorageDelete final : public PhysicalOperator {
public:
	CV2StorageDelete(PhysicalPlan &physical_plan, vector<LogicalType> types, TableCatalogEntry &table,
	                 shared_ptr<CV2StorageCallbacks> callbacks, void *catalog_data, bool can_match, string predicate,
	                 idx_t estimated_cardinality)
	    : PhysicalOperator(physical_plan, PhysicalOperatorType::EXTENSION, std::move(types), estimated_cardinality),
	      table(table), callbacks(std::move(callbacks)), catalog_data(catalog_data), can_match(can_match),
	      predicate(std::move(predicate)) {
	}

	string GetName() const override {
		return "STORAGE_EXTENSION_DELETE";
	}

	InsertionOrderPreservingMap<string> ParamsToString() const override {
		InsertionOrderPreservingMap<string> result;
		result["Table"] = table.name.GetIdentifierName();
		return result;
	}

	SourceResultType GetDataInternal(ExecutionContext &context, DataChunk &chunk,
	                                 OperatorSourceInput &input) const override {
		idx_t row_count = 0;
		if (can_match) {
			CV2StorageDeleteInfo info(callbacks, catalog_data, table.ParentSchema().name, table.name, predicate);
			InvokeStorageCallback(callbacks->delete_rows, info, context.client);
			row_count = info.out_row_count;
		}
		chunk.SetCardinality(1);
		chunk.SetValue(0, 0, Value::BIGINT(NumericCast<int64_t>(row_count)));
		return SourceResultType::FINISHED;
	}

	bool IsSource() const override {
		return true;
	}

private:
	TableCatalogEntry &table;
	shared_ptr<CV2StorageCallbacks> callbacks;
	void *catalog_data;
	bool can_match;
	string predicate;
};

class CV2StorageCatalog final : public Catalog {
public:
	CV2StorageCatalog(AttachedDatabase &db, string type_name, string path, shared_ptr<CV2StorageCallbacks> callbacks,
	                  shared_ptr<CV2UserData> catalog_data, optional<Identifier> default_schema)
	    : Catalog(db), type_name(std::move(type_name)), path(std::move(path)), callbacks(std::move(callbacks)),
	      catalog_data(std::move(catalog_data)), default_schema(std::move(default_schema)) {
	}

	void Initialize(bool load_builtin) override {
	}

	string GetCatalogType() override {
		return type_name;
	}

	optional<Identifier> GetDefaultSchema() const override {
		if (default_schema) {
			return default_schema;
		}
		return Catalog::GetDefaultSchema();
	}

	optional_ptr<CatalogEntry> CreateSchema(CatalogTransaction transaction, CreateSchemaInfo &info) override {
		ThrowReadOnly(GetName());
	}

	void DropSchema(ClientContext &context, DropInfo &info) override {
		ThrowReadOnly(GetName());
	}

	optional_ptr<SchemaCatalogEntry> LookupSchema(CatalogTransaction transaction, const EntryLookupInfo &schema_lookup,
	                                              OnEntryNotFound if_not_found) override;

	void ScanSchemas(ClientContext &context, std::function<void(SchemaCatalogEntry &)> callback) override;

	PhysicalOperator &PlanCreateTableAs(ClientContext &context, PhysicalPlanGenerator &planner, LogicalCreateTable &op,
	                                    PhysicalOperator &plan) override {
		ThrowReadOnly(GetName());
	}
	PhysicalOperator &PlanInsert(ClientContext &context, PhysicalPlanGenerator &planner, LogicalInsert &op,
	                             optional_ptr<PhysicalOperator> plan) override {
		if (!callbacks->CanInsert()) {
			ThrowReadOnly(GetName());
		}
		if (op.return_chunk) {
			throw NotImplementedException("INSERT ... RETURNING is not supported for databases attached through a C "
			                              "API storage extension");
		}
		if (op.on_conflict_info.action_type != OnConflictAction::THROW) {
			throw NotImplementedException("INSERT ... ON CONFLICT is not supported for databases attached through a C "
			                              "API storage extension");
		}
		if (!plan) {
			throw InternalException("INSERT into a storage extension table without an input plan");
		}
		if (!op.column_index_map.empty()) {
			plan = planner.ResolveDefaultsProjection(op, *plan);
		}
		auto &insert =
		    planner.Make<CV2StorageInsert>(op.types, op.table, callbacks, CatalogData(), op.estimated_cardinality);
		insert.children.push_back(*plan);
		return insert;
	}
	PhysicalOperator &PlanDelete(ClientContext &context, PhysicalPlanGenerator &planner, LogicalDelete &op) override {
		if (!callbacks->CanDelete()) {
			ThrowReadOnly(GetName());
		}
		if (op.return_chunk) {
			throw NotImplementedException("DELETE ... RETURNING is not supported for databases attached through a C "
			                              "API storage extension");
		}
		if (!op.pushdown_condition) {
			ThrowDeleteUnsupported(op.table);
		}
		// The plan below the delete is not executed: the optimizer may have taken conditions into the scan or
		// rewritten them using the scan's statistics, so the predicate is rendered from the condition as bound.
		string predicate;
		auto can_match = CV2DeletePredicate(context, op.table).Render(*op.pushdown_condition, predicate);
		return planner.Make<CV2StorageDelete>(op.types, op.table, callbacks, CatalogData(), can_match,
		                                      std::move(predicate), op.estimated_cardinality);
	}
	//! Reached by MERGE INTO, whose delete actions are not pushed down.
	PhysicalOperator &PlanDelete(ClientContext &context, PhysicalPlanGenerator &planner, LogicalDelete &op,
	                             PhysicalOperator &plan) override {
		ThrowReadOnly(GetName());
	}
	PhysicalOperator &PlanUpdate(ClientContext &context, PhysicalPlanGenerator &planner, LogicalUpdate &op,
	                             PhysicalOperator &plan) override {
		ThrowReadOnly(GetName());
	}
	//! MERGE INTO plans its insert actions through PlanInsert, which would accept them.
	PhysicalOperator &PlanMergeInto(ClientContext &context, PhysicalPlanGenerator &planner, LogicalMergeInto &op,
	                                PhysicalOperator &plan) override {
		if (!callbacks->CanInsert()) {
			return Catalog::PlanMergeInto(context, planner, op, plan);
		}
		throw NotImplementedException("MERGE INTO and INSERT ... ON CONFLICT are not supported for databases attached "
		                              "through a C API storage extension");
	}

	DatabaseSize GetDatabaseSize(ClientContext &context) override {
		return DatabaseSize();
	}

	bool InMemory() override {
		return false;
	}

	string GetDBPath() override {
		return path;
	}

	const CV2StorageCallbacks &Callbacks() const {
		return *callbacks;
	}

	void *CatalogData() const {
		return catalog_data ? catalog_data->GetData() : nullptr;
	}

private:
	//! Loads the schema list on first use. False when it is not loaded and cannot be without a client context.
	bool EnsureSchemas(optional_ptr<ClientContext> context);
	//! Asks the extension for its schemas and adds the ones it has not reported before.
	void ListSchemas(ClientContext &context);
	optional_ptr<SchemaCatalogEntry> FindSchema(const Identifier &schema_name);

	string type_name;
	string path;
	shared_ptr<CV2StorageCallbacks> callbacks;
	shared_ptr<CV2UserData> catalog_data;
	optional<Identifier> default_schema;

	mutex schemas_lock;
	bool schemas_loaded = false;
	//! In the order the callback reported them.
	vector<unique_ptr<CV2StorageSchemaEntry>> schemas;
	identifier_map_t<CV2StorageSchemaEntry *> schemas_by_name;
};

class CV2StorageSchemaEntry final : public SchemaCatalogEntry {
public:
	CV2StorageSchemaEntry(CV2StorageCatalog &catalog, CreateSchemaInfo &info)
	    : SchemaCatalogEntry(catalog, info), storage_catalog(catalog) {
	}

	void Scan(ClientContext &context, CatalogType type, const std::function<void(CatalogEntry &)> &callback) override {
		if (type != CatalogType::TABLE_ENTRY) {
			return;
		}
		auto names = TableNames(context);
		for (auto &table_name : *names) {
			context.InterruptCheck();
			optional_ptr<CatalogEntry> entry;
			bool bound = false;
			{
				lock_guard<mutex> guard(tables_lock);
				auto cached = tables.find(table_name);
				if (cached != tables.end()) {
					entry = cached->second.get();
					bound = true;
				} else {
					auto failed = failed_in_listing.find(table_name);
					if (failed != failed_in_listing.end() &&
					    StorageClockNow() - failed->second < STORAGE_LISTING_FAILED_BIND_RETRY_INTERVAL) {
						continue;
					}
				}
			}
			if (!bound) {
				try {
					entry = GetTable(context, table_name);
				} catch (std::exception &ex) {
					// A cancelled remote call usually fails with an IO error; that says nothing about the table.
					context.BlockingInterruptCheck();
					ErrorData error(ex);
					if (error.Type() == ExceptionType::INTERRUPT) {
						throw;
					}
					// Left out of this listing either way; looking it up by name asks again and reports why.
					if (IsBindFailure(error)) {
						lock_guard<mutex> guard(tables_lock);
						failed_in_listing[table_name] = StorageClockNow();
					}
					continue;
				}
			}
			if (entry) {
				callback(*entry);
			}
		}
	}

	void Scan(CatalogType type, const std::function<void(CatalogEntry &)> &callback) override {
		if (type != CatalogType::TABLE_ENTRY) {
			return;
		}
		lock_guard<mutex> guard(tables_lock);
		if (!table_names) {
			return;
		}
		for (auto &table_name : *table_names) {
			auto entry = tables.find(table_name);
			if (entry != tables.end() && entry->second) {
				callback(*entry->second);
			}
		}
	}

	optional_ptr<CatalogEntry> LookupEntry(CatalogTransaction transaction,
	                                       const EntryLookupInfo &lookup_info) override {
		if (lookup_info.GetCatalogType() != CatalogType::TABLE_ENTRY || !transaction.context) {
			return nullptr;
		}
		return GetTable(*transaction.context, Identifier(lookup_info.GetEntryName()));
	}

	//! Ranks names only: the default would bind every table to suggest one for a typo.
	SimilarCatalogEntry GetSimilarEntry(CatalogTransaction transaction, const EntryLookupInfo &lookup_info) override {
		SimilarCatalogEntry result;
		if (lookup_info.GetCatalogType() != CatalogType::TABLE_ENTRY || !transaction.context) {
			return result;
		}
		auto names = TableNames(*transaction.context);
		for (auto &table_name : *names) {
			auto score = StringUtil::SimilarityRating(table_name.GetIdentifierName(), lookup_info.GetEntryName());
			if (score > result.score) {
				result.score = score;
				result.name = table_name;
			}
		}
		return result;
	}

	optional_ptr<CatalogEntry> CreateIndex(CatalogTransaction transaction, CreateIndexInfo &info,
	                                       TableCatalogEntry &table) override {
		ThrowReadOnly(catalog.GetName());
	}
	optional_ptr<CatalogEntry> CreateFunction(CatalogTransaction transaction, CreateFunctionInfo &info) override {
		ThrowReadOnly(catalog.GetName());
	}
	optional_ptr<CatalogEntry> CreateTable(CatalogTransaction transaction, BoundCreateTableInfo &info) override {
		ThrowReadOnly(catalog.GetName());
	}
	optional_ptr<CatalogEntry> CreateView(CatalogTransaction transaction, CreateViewInfo &info) override {
		ThrowReadOnly(catalog.GetName());
	}
	optional_ptr<CatalogEntry> CreateSequence(CatalogTransaction transaction, CreateSequenceInfo &info) override {
		ThrowReadOnly(catalog.GetName());
	}
	optional_ptr<CatalogEntry> CreateType(CatalogTransaction transaction, CreateTypeInfo &info) override {
		ThrowReadOnly(catalog.GetName());
	}
	void DropEntry(ClientContext &context, DropInfo &info) override {
		ThrowReadOnly(catalog.GetName());
	}
	void Alter(CatalogTransaction transaction, AlterInfo &info) override {
		ThrowReadOnly(catalog.GetName());
	}

private:
	//! False for errors that say nothing about the table itself.
	static bool IsBindFailure(const ErrorData &error) {
		switch (error.Type()) {
		case ExceptionType::OUT_OF_MEMORY:
		case ExceptionType::FATAL:
		case ExceptionType::INTERNAL:
			return false;
		default:
			return true;
		}
	}

	//! The listed table names, loaded on first use. A snapshot: listing again replaces it.
	shared_ptr<const vector<Identifier>> TableNames(ClientContext &context) {
		{
			lock_guard<mutex> guard(tables_lock);
			if (table_names) {
				return table_names;
			}
		}
		return ListTables(context);
	}

	//! Asks the extension for the tables of this schema and adds the ones it has not reported before.
	shared_ptr<const vector<Identifier>> ListTables(ClientContext &context) {
		// Callbacks run unlocked: they may query the catalog of this very database.
		CV2StorageListInfo info(storage_catalog.Callbacks(), storage_catalog.CatalogData());
		info.schema = name;
		InvokeStorageCallback(storage_catalog.Callbacks().list_tables, info, context);

		lock_guard<mutex> guard(tables_lock);
		auto names = table_names ? make_shared_ptr<vector<Identifier>>(*table_names)
		                         : make_shared_ptr<vector<Identifier>>();
		for (auto &table_name : info.out_names) {
			if (listed.insert(table_name).second) {
				names->push_back(table_name);
			}
		}
		table_names = std::move(names);
		return table_names;
	}

	//! The listed spelling of a table, which is what the extension knows it by. False when it is not listed.
	bool FindListed(const Identifier &requested, Identifier &table_name) {
		lock_guard<mutex> guard(tables_lock);
		auto listed_entry = listed.find(requested);
		if (listed_entry == listed.end()) {
			return false;
		}
		table_name = *listed_entry;
		return true;
	}

	optional_ptr<CatalogEntry> GetTable(ClientContext &context, const Identifier &requested) {
		bool listed_now;
		{
			lock_guard<mutex> guard(tables_lock);
			listed_now = !table_names;
		}
		TableNames(context);
		Identifier table_name;
		if (!FindListed(requested, table_name)) {
			// The table may have been created since the schema was listed.
			if (listed_now) {
				return nullptr;
			}
			ListTables(context);
			if (!FindListed(requested, table_name)) {
				return nullptr;
			}
		}
		{
			lock_guard<mutex> guard(tables_lock);
			auto entry = tables.find(table_name);
			if (entry != tables.end()) {
				return entry->second.get();
			}
		}

		CV2StorageBindInfo call(storage_catalog.Callbacks(), storage_catalog.CatalogData(), name, table_name);
		InvokeStorageCallback(storage_catalog.Callbacks().bind_table, call, context);

		unique_ptr<CV2StorageTableEntry> table;
		if (call.has_function) {
			unique_ptr<CV2BoundScan> scan;
			ColumnList columns;
			if (call.out_columns.LogicalColumnCount() > 0) {
				columns = call.out_columns.Copy();
			} else {
				scan = make_uniq<CV2BoundScan>(CV2StorageTableEntry::BindScan(context, call));
				for (idx_t i = 0; i < scan->types.size(); i++) {
					columns.AddColumn(ColumnDefinition(scan->names[i], scan->types[i]));
				}
			}
			CreateTableInfo create_info(*this, table_name);
			create_info.columns = std::move(columns);
			table = make_uniq<CV2StorageTableEntry>(catalog, *this, create_info, std::move(call));
			if (scan) {
				table->SetPendingScan(context, std::move(scan));
			}
		}

		lock_guard<mutex> guard(tables_lock);
		failed_in_listing.erase(table_name);
		auto entry = tables.find(table_name);
		if (entry != tables.end()) {
			// Another connection bound it first.
			return entry->second.get();
		}
		auto result = table.get();
		tables[table_name] = std::move(table);
		return result;
	}

	CV2StorageCatalog &storage_catalog;

	mutex tables_lock;
	//! Null until the schema is first listed.
	shared_ptr<const vector<Identifier>> table_names;
	identifier_set_t listed;
	//! A null entry caches a listed table the bind callback declined.
	identifier_map_t<unique_ptr<CV2StorageTableEntry>> tables;
	//! When a listed table last failed to bind during a listing. Listings skip it for
	//! STORAGE_LISTING_FAILED_BIND_RETRY_INTERVAL after that; lookups by name always bind.
	identifier_map_t<std::chrono::steady_clock::time_point> failed_in_listing;
};

bool CV2StorageCatalog::EnsureSchemas(optional_ptr<ClientContext> context) {
	{
		lock_guard<mutex> guard(schemas_lock);
		if (schemas_loaded) {
			return true;
		}
	}
	if (!context) {
		return false;
	}
	ListSchemas(*context);
	return true;
}

void CV2StorageCatalog::ListSchemas(ClientContext &context) {
	CV2StorageListInfo info(*callbacks, CatalogData());
	InvokeStorageCallback(callbacks->list_schemas, info, context);

	lock_guard<mutex> guard(schemas_lock);
	for (auto &schema_name : info.out_names) {
		if (schemas_by_name.find(schema_name) != schemas_by_name.end()) {
			continue;
		}
		CreateSchemaInfo create_info;
		create_info.SetSchema(schema_name);
		create_info.internal = false;
		auto schema = make_uniq<CV2StorageSchemaEntry>(*this, create_info);
		schemas_by_name[schema_name] = schema.get();
		schemas.push_back(std::move(schema));
	}
	schemas_loaded = true;
}

optional_ptr<SchemaCatalogEntry> CV2StorageCatalog::FindSchema(const Identifier &schema_name) {
	lock_guard<mutex> guard(schemas_lock);
	auto entry = schemas_by_name.find(schema_name);
	if (entry == schemas_by_name.end()) {
		return nullptr;
	}
	return entry->second;
}

optional_ptr<SchemaCatalogEntry> CV2StorageCatalog::LookupSchema(CatalogTransaction transaction,
                                                                 const EntryLookupInfo &schema_lookup,
                                                                 OnEntryNotFound if_not_found) {
	optional_ptr<SchemaCatalogEntry> result;
	bool listed_now;
	{
		lock_guard<mutex> guard(schemas_lock);
		listed_now = !schemas_loaded;
	}
	if (EnsureSchemas(transaction.context)) {
		Identifier schema_name(schema_lookup.GetEntryName());
		result = FindSchema(schema_name);
		// The schema may have been created since the schemas were listed.
		if (!result && !listed_now && transaction.context) {
			ListSchemas(*transaction.context);
			result = FindSchema(schema_name);
		}
	}
	if (!result && if_not_found == OnEntryNotFound::THROW_EXCEPTION) {
		throw CatalogException(schema_lookup.GetErrorContext(), "Schema with name \"%s\" does not exist in \"%s\"",
		                       schema_lookup.GetEntryName(), GetName().GetIdentifierName());
	}
	return result;
}

void CV2StorageCatalog::ScanSchemas(ClientContext &context, std::function<void(SchemaCatalogEntry &)> callback) {
	EnsureSchemas(&context);
	vector<reference<SchemaCatalogEntry>> snapshot;
	{
		lock_guard<mutex> guard(schemas_lock);
		for (auto &schema : schemas) {
			snapshot.push_back(*schema);
		}
	}
	for (auto &schema : snapshot) {
		callback(schema.get());
	}
}

//----------------------------------------------------------------------------------------------------------------------
// Transactions: the catalog is read-only, so a transaction holds nothing.
//----------------------------------------------------------------------------------------------------------------------

class CV2StorageTransactionManager final : public TransactionManager {
public:
	explicit CV2StorageTransactionManager(AttachedDatabase &db) : TransactionManager(db) {
	}

	Transaction &StartTransaction(ClientContext &context) override {
		auto transaction = make_uniq<Transaction>(*this, context);
		auto &result = *transaction;
		lock_guard<mutex> guard(lock);
		transactions[result] = std::move(transaction);
		return result;
	}

	ErrorData CommitTransaction(ClientContext &context, Transaction &transaction) override {
		RemoveTransaction(transaction);
		return ErrorData();
	}

	void RollbackTransaction(Transaction &transaction) override {
		RemoveTransaction(transaction);
	}

	void Checkpoint(ClientContext &context, bool force) override {
	}

private:
	void RemoveTransaction(Transaction &transaction) {
		lock_guard<mutex> guard(lock);
		transactions.erase(transaction);
	}

	mutex lock;
	reference_map_t<Transaction, unique_ptr<Transaction>> transactions;
};

//----------------------------------------------------------------------------------------------------------------------
// Storage extension
//----------------------------------------------------------------------------------------------------------------------

struct CV2StorageExtensionInfo final : public StorageExtensionInfo {
	string type_name;
	shared_ptr<CV2StorageCallbacks> callbacks;
};

static unique_ptr<Catalog> CV2StorageAttach(optional_ptr<StorageExtensionInfo> storage_info, ClientContext &context,
                                            AttachedDatabase &db, const string &name, AttachInfo &info,
                                            AttachOptions &options) {
	auto &extension_info = static_cast<CV2StorageExtensionInfo &>(*storage_info);
	auto &callbacks = *extension_info.callbacks;

	CV2StorageAttachInfo attach(callbacks);
	attach.name = Identifier(name);
	attach.path = info.path;
	for (auto &option : options.options) {
		attach.options.emplace_back(Identifier(StringUtil::Lower(option.first)), option.second);
	}
	std::sort(attach.options.begin(), attach.options.end(),
	          [](const std::pair<Identifier, Value> &a, const std::pair<Identifier, Value> &b) {
		          return a.first.GetIdentifierName() < b.first.GetIdentifierName();
	          });
	InvokeStorageCallback(callbacks.attach, attach, context);

	return make_uniq<CV2StorageCatalog>(db, extension_info.type_name, info.path, extension_info.callbacks,
	                                    std::move(attach.out_catalog_data), std::move(attach.out_default_schema));
}

static unique_ptr<TransactionManager> CV2StorageCreateTransactionManager(optional_ptr<StorageExtensionInfo>,
                                                                         AttachedDatabase &db, Catalog &) {
	return make_uniq<CV2StorageTransactionManager>(db);
}

class CV2StorageExtension {
public:
	explicit CV2StorageExtension(DatabaseInstance &db) : db(db), callbacks(make_shared_ptr<CV2StorageCallbacks>()) {
	}

	void Register(DatabaseInstance &target, const string &type_name) {
		CheckRegistrationTarget(db, target, "storage extension");
		if (!callbacks->attach || !callbacks->list_schemas || !callbacks->list_tables || !callbacks->bind_table) {
			throw InvalidInputException(
			    "The attach, list-schemas, list-tables and bind-table callbacks must all be set "
			    "for the storage extension.");
		}
		if (type_name.empty()) {
			throw InvalidInputException("The storage type name cannot be empty.");
		}
		if (registered) {
			throw InvalidInputException("The storage extension is already registered.");
		}
		auto &config = DBConfig::GetConfig(target);
		if (StorageExtension::Find(config, type_name)) {
			throw InvalidInputException("A storage extension of type \"%s\" is already registered.", type_name);
		}

		auto info = make_shared_ptr<CV2StorageExtensionInfo>();
		info->type_name = type_name;
		// A copy: setters called after registration must not reach the registered extension.
		info->callbacks = make_shared_ptr<CV2StorageCallbacks>(*callbacks);

		auto extension = make_shared_ptr<StorageExtension>();
		extension->attach = CV2StorageAttach;
		extension->create_transaction_manager = CV2StorageCreateTransactionManager;
		extension->storage_info = std::move(info);
		StorageExtension::Register(config, type_name, std::move(extension));
		registered = true;
	}

	DatabaseInstance &db;
	shared_ptr<CV2StorageCallbacks> callbacks;
	bool registered = false;
};

static auto Convert(duckdb_v2_storage_extension_handle storage) -> CV2StorageExtension * {
	return reinterpret_cast<CV2StorageExtension *>(storage);
}
static auto Convert(CV2StorageExtension *storage) -> duckdb_v2_storage_extension_handle {
	return reinterpret_cast<duckdb_v2_storage_extension_handle>(storage);
}

} // namespace duckdb::capiv2

//----------------------------------------------------------------------------------------------------------------------
// Public Functions
//----------------------------------------------------------------------------------------------------------------------

using namespace duckdb::capiv2;

DUCKDB_V2_ERROR duckdb_v2_storage_extension_create(duckdb_v2_factory_handle factory,
                                                   duckdb_v2_storage_extension_handle *storage,
                                                   duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(factory);
	DUCKDB_CHECK_ARG(storage);
	*storage = nullptr;
	return WithErrorHandler(err, [&]() {
		auto result = duckdb::make_uniq<CV2StorageExtension>(Convert(factory)->GetDatabase());
		*storage = Convert(result.release());
	});
}

DUCKDB_V2_ERROR duckdb_v2_storage_extension_set_attach(duckdb_v2_storage_extension_handle storage,
                                                       duckdb_v2_storage_attach_callback_fn callback,
                                                       duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(storage);
	return WithErrorHandler(err, [&]() { Convert(storage)->callbacks->attach = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_storage_extension_set_list_schemas(duckdb_v2_storage_extension_handle storage,
                                                             duckdb_v2_storage_list_callback_fn callback,
                                                             duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(storage);
	return WithErrorHandler(err, [&]() { Convert(storage)->callbacks->list_schemas = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_storage_extension_set_list_tables(duckdb_v2_storage_extension_handle storage,
                                                            duckdb_v2_storage_list_callback_fn callback,
                                                            duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(storage);
	return WithErrorHandler(err, [&]() { Convert(storage)->callbacks->list_tables = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_storage_extension_set_bind_table(duckdb_v2_storage_extension_handle storage,
                                                           duckdb_v2_storage_bind_callback_fn callback,
                                                           duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(storage);
	return WithErrorHandler(err, [&]() { Convert(storage)->callbacks->bind_table = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_storage_extension_set_user_data(duckdb_v2_storage_extension_handle storage,
                                                          duckdb_v2_opaque *data, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(storage);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() {
		Convert(storage)->callbacks->user_data =
		    duckdb::make_shared_ptr<CV2UserData>(data->ptr, data->destroy, data->equals);
	});
}

DUCKDB_V2_ERROR duckdb_v2_storage_attach_info_get_user_data(duckdb_v2_storage_attach_info_handle info, void **data,
                                                            duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->callbacks.UserData(); });
}

DUCKDB_V2_ERROR duckdb_v2_storage_attach_info_get_name(duckdb_v2_storage_attach_info_handle info,
                                                       duckdb_v2_identifier_t *name, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(name);
	*name = duckdb_v2_identifier_t {nullptr, 0};
	return WithErrorHandler(err, [&]() { *name = Convert(Convert(info)->name); });
}

DUCKDB_V2_ERROR duckdb_v2_storage_attach_info_get_path(duckdb_v2_storage_attach_info_handle info, duckdb_v2_str *path,
                                                       duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(path);
	*path = duckdb_v2_str {nullptr, 0};
	return WithErrorHandler(err, [&]() { *path = Convert(Convert(info)->path); });
}

DUCKDB_V2_ERROR duckdb_v2_storage_attach_info_get_option_count(duckdb_v2_storage_attach_info_handle info, idx_t *count,
                                                               duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(count);
	return WithErrorHandler(err, [&]() { *count = Convert(info)->options.size(); });
}

static auto GetAttachOption(duckdb_v2_storage_attach_info_handle info, idx_t index)
    -> std::pair<duckdb::Identifier, duckdb::Value> & {
	auto &options = Convert(info)->options;
	if (index >= options.size()) {
		throw duckdb::InvalidInputException("Option index %llu is out of range: the ATTACH has %llu options.", index,
		                                    options.size());
	}
	return options[index];
}

DUCKDB_V2_ERROR duckdb_v2_storage_attach_info_get_option_name(duckdb_v2_storage_attach_info_handle info, idx_t index,
                                                              duckdb_v2_identifier_t *name,
                                                              duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(name);
	*name = duckdb_v2_identifier_t {nullptr, 0};
	return WithErrorHandler(err, [&]() { *name = Convert(GetAttachOption(info, index).first); });
}

DUCKDB_V2_ERROR duckdb_v2_storage_attach_info_get_option_value(duckdb_v2_storage_attach_info_handle info, idx_t index,
                                                               duckdb_v2_value_handle *value,
                                                               duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(value);
	*value = nullptr;
	return WithErrorHandler(err, [&]() { *value = Convert(new duckdb::Value(GetAttachOption(info, index).second)); });
}

DUCKDB_V2_ERROR duckdb_v2_storage_attach_info_set_catalog_data(duckdb_v2_storage_attach_info_handle info,
                                                               duckdb_v2_opaque *data,
                                                               duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() {
		Convert(info)->out_catalog_data = duckdb::make_shared_ptr<CV2UserData>(data->ptr, data->destroy, data->equals);
	});
}

DUCKDB_V2_ERROR duckdb_v2_storage_attach_info_set_default_schema(duckdb_v2_storage_attach_info_handle info,
                                                                 const duckdb_v2_identifier_t *schema,
                                                                 duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(schema);
	return WithErrorHandler(err, [&]() {
		auto name = duckdb::Identifier(ConvertIdentifierName(schema));
		if (name.empty()) {
			throw duckdb::InvalidInputException("The default schema cannot be empty.");
		}
		Convert(info)->out_default_schema = std::move(name);
	});
}

DUCKDB_V2_ERROR duckdb_v2_storage_list_info_get_user_data(duckdb_v2_storage_list_info_handle info, void **data,
                                                          duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->callbacks.UserData(); });
}

DUCKDB_V2_ERROR duckdb_v2_storage_list_info_get_catalog_data(duckdb_v2_storage_list_info_handle info, void **data,
                                                             duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->catalog_data; });
}

DUCKDB_V2_ERROR duckdb_v2_storage_list_info_get_schema_name(duckdb_v2_storage_list_info_handle info,
                                                            duckdb_v2_identifier_t *schema,
                                                            duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(schema);
	*schema = duckdb_v2_identifier_t {nullptr, 0};
	return WithErrorHandler(err, [&]() {
		auto &list = *Convert(info);
		if (!list.schema) {
			throw duckdb::InvalidInputException(
			    "duckdb_v2_storage_list_info_get_schema_name is only valid when listing the tables of a schema.");
		}
		*schema = Convert(*list.schema);
	});
}

DUCKDB_V2_ERROR duckdb_v2_storage_list_info_add_name(duckdb_v2_storage_list_info_handle info,
                                                     const duckdb_v2_identifier_t *name,
                                                     duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(name);
	return WithErrorHandler(err, [&]() {
		auto &list = *Convert(info);
		auto identifier = duckdb::Identifier(ConvertIdentifierName(name));
		if (identifier.empty()) {
			throw duckdb::InvalidInputException("Schema and table names cannot be empty.");
		}
		if (list.seen.insert(identifier).second) {
			list.out_names.push_back(std::move(identifier));
		}
	});
}

DUCKDB_V2_ERROR duckdb_v2_storage_bind_info_get_user_data(duckdb_v2_storage_bind_info_handle info, void **data,
                                                          duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->callbacks.UserData(); });
}

DUCKDB_V2_ERROR duckdb_v2_storage_bind_info_get_catalog_data(duckdb_v2_storage_bind_info_handle info, void **data,
                                                             duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->catalog_data; });
}

DUCKDB_V2_ERROR duckdb_v2_storage_bind_info_get_schema_name(duckdb_v2_storage_bind_info_handle info,
                                                            duckdb_v2_identifier_t *schema,
                                                            duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(schema);
	*schema = duckdb_v2_identifier_t {nullptr, 0};
	return WithErrorHandler(err, [&]() { *schema = Convert(Convert(info)->schema); });
}

DUCKDB_V2_ERROR duckdb_v2_storage_bind_info_get_table_name(duckdb_v2_storage_bind_info_handle info,
                                                           duckdb_v2_identifier_t *table,
                                                           duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(table);
	*table = duckdb_v2_identifier_t {nullptr, 0};
	return WithErrorHandler(err, [&]() { *table = Convert(Convert(info)->table); });
}

DUCKDB_V2_ERROR duckdb_v2_storage_bind_info_set_function_name(duckdb_v2_storage_bind_info_handle info,
                                                              duckdb_v2_qname_handle name,
                                                              duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(name);
	return WithErrorHandler(err, [&]() {
		auto &call = *Convert(info);
		call.out_function_name = *Convert(name);
		call.has_function = true;
	});
}

DUCKDB_V2_ERROR duckdb_v2_storage_bind_info_add_argument(duckdb_v2_storage_bind_info_handle info,
                                                         duckdb_v2_value_handle value,
                                                         duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(value);
	return WithErrorHandler(err, [&]() {
		auto &call = *Convert(info);
		call.RequireFunction("duckdb_v2_storage_bind_info_add_argument");
		call.out_arguments.push_back(*Convert(value));
	});
}

DUCKDB_V2_ERROR duckdb_v2_storage_bind_info_add_named_argument(duckdb_v2_storage_bind_info_handle info,
                                                               const duckdb_v2_identifier_t *name,
                                                               duckdb_v2_value_handle value,
                                                               duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(name);
	DUCKDB_CHECK_ARG(value);
	return WithErrorHandler(err, [&]() {
		auto &call = *Convert(info);
		call.RequireFunction("duckdb_v2_storage_bind_info_add_named_argument");
		call.out_named_arguments.emplace_back(duckdb::Identifier(ConvertIdentifierName(name)), *Convert(value));
	});
}

DUCKDB_V2_ERROR duckdb_v2_storage_bind_info_add_column(duckdb_v2_storage_bind_info_handle info,
                                                       const duckdb_v2_identifier_t *name,
                                                       duckdb_v2_logical_type_handle type,
                                                       duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(name);
	DUCKDB_CHECK_ARG(type);
	return WithErrorHandler(err, [&]() {
		auto column_name = duckdb::Identifier(ConvertIdentifierName(name));
		if (column_name.empty()) {
			throw duckdb::InvalidInputException("Column names cannot be empty.");
		}
		auto &columns = Convert(info)->out_columns;
		if (columns.ColumnExists(column_name)) {
			throw duckdb::InvalidInputException("Column \"%s\" is declared twice.", column_name.GetIdentifierName());
		}
		auto type_ref = Convert(type);
		const duckdb::LogicalType &column_type = *type_ref;
		columns.AddColumn(duckdb::ColumnDefinition(std::move(column_name), column_type));
	});
}

DUCKDB_V2_ERROR duckdb_v2_storage_extension_set_insert(duckdb_v2_storage_extension_handle storage,
                                                       duckdb_v2_storage_insert_begin_callback_fn begin,
                                                       duckdb_v2_storage_insert_append_callback_fn append,
                                                       duckdb_v2_storage_insert_finish_callback_fn finish,
                                                       duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(storage);
	DUCKDB_CHECK_ARG(begin);
	DUCKDB_CHECK_ARG(append);
	DUCKDB_CHECK_ARG(finish);
	return WithErrorHandler(err, [&]() {
		auto &callbacks = *Convert(storage)->callbacks;
		callbacks.insert_begin = begin;
		callbacks.insert_append = append;
		callbacks.insert_finish = finish;
	});
}

DUCKDB_V2_ERROR duckdb_v2_storage_insert_info_get_user_data(duckdb_v2_storage_insert_info_handle info, void **data,
                                                            duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->callbacks->UserData(); });
}

DUCKDB_V2_ERROR duckdb_v2_storage_insert_info_get_catalog_data(duckdb_v2_storage_insert_info_handle info, void **data,
                                                               duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->catalog_data; });
}

DUCKDB_V2_ERROR duckdb_v2_storage_insert_info_get_schema_name(duckdb_v2_storage_insert_info_handle info,
                                                              duckdb_v2_identifier_t *schema,
                                                              duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(schema);
	*schema = duckdb_v2_identifier_t {nullptr, 0};
	return WithErrorHandler(err, [&]() { *schema = Convert(Convert(info)->schema); });
}

DUCKDB_V2_ERROR duckdb_v2_storage_insert_info_get_table_name(duckdb_v2_storage_insert_info_handle info,
                                                             duckdb_v2_identifier_t *table,
                                                             duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(table);
	*table = duckdb_v2_identifier_t {nullptr, 0};
	return WithErrorHandler(err, [&]() { *table = Convert(Convert(info)->table); });
}

DUCKDB_V2_ERROR duckdb_v2_storage_insert_info_get_column_count(duckdb_v2_storage_insert_info_handle info, idx_t *count,
                                                               duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(count);
	return WithErrorHandler(err, [&]() { *count = Convert(info)->column_types.size(); });
}

DUCKDB_V2_ERROR duckdb_v2_storage_insert_info_get_column_name(duckdb_v2_storage_insert_info_handle info, idx_t index,
                                                              duckdb_v2_identifier_t *name,
                                                              duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(name);
	*name = duckdb_v2_identifier_t {nullptr, 0};
	return WithErrorHandler(err, [&]() {
		auto &insert = *Convert(info);
		*name = Convert(insert.column_names[insert.CheckColumnIndex(index)]);
	});
}

DUCKDB_V2_ERROR duckdb_v2_storage_insert_info_get_column_type(duckdb_v2_storage_insert_info_handle info, idx_t index,
                                                              duckdb_v2_logical_type_handle *type,
                                                              duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(type);
	*type = nullptr;
	return WithErrorHandler(err, [&]() {
		auto &insert = *Convert(info);
		*type = Convert(insert.column_types[insert.CheckColumnIndex(index)]);
	});
}

DUCKDB_V2_ERROR duckdb_v2_storage_insert_info_set_state(duckdb_v2_storage_insert_info_handle info,
                                                        duckdb_v2_opaque *state, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(state);
	return WithErrorHandler(err, [&]() {
		Convert(info)->state->data = duckdb::make_uniq<CV2UserData>(state->ptr, state->destroy, state->equals);
	});
}

DUCKDB_V2_ERROR duckdb_v2_storage_insert_info_get_state(duckdb_v2_storage_insert_info_handle info, void **state,
                                                        duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(state);
	return WithErrorHandler(err, [&]() {
		auto &insert = *Convert(info);
		*state = insert.state->data ? insert.state->data->GetData() : nullptr;
	});
}

DUCKDB_V2_ERROR duckdb_v2_storage_extension_set_delete(duckdb_v2_storage_extension_handle storage,
                                                       duckdb_v2_storage_delete_callback_fn callback,
                                                       duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(storage);
	DUCKDB_CHECK_ARG(callback);
	return WithErrorHandler(err, [&]() { Convert(storage)->callbacks->delete_rows = callback; });
}

DUCKDB_V2_ERROR duckdb_v2_storage_delete_info_get_user_data(duckdb_v2_storage_delete_info_handle info, void **data,
                                                            duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->callbacks->UserData(); });
}

DUCKDB_V2_ERROR duckdb_v2_storage_delete_info_get_catalog_data(duckdb_v2_storage_delete_info_handle info, void **data,
                                                               duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(data);
	return WithErrorHandler(err, [&]() { *data = Convert(info)->catalog_data; });
}

DUCKDB_V2_ERROR duckdb_v2_storage_delete_info_get_schema_name(duckdb_v2_storage_delete_info_handle info,
                                                              duckdb_v2_identifier_t *schema,
                                                              duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(schema);
	*schema = duckdb_v2_identifier_t {nullptr, 0};
	return WithErrorHandler(err, [&]() { *schema = Convert(Convert(info)->schema); });
}

DUCKDB_V2_ERROR duckdb_v2_storage_delete_info_get_table_name(duckdb_v2_storage_delete_info_handle info,
                                                             duckdb_v2_identifier_t *table,
                                                             duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(table);
	*table = duckdb_v2_identifier_t {nullptr, 0};
	return WithErrorHandler(err, [&]() { *table = Convert(Convert(info)->table); });
}

DUCKDB_V2_ERROR duckdb_v2_storage_delete_info_get_predicate(duckdb_v2_storage_delete_info_handle info,
                                                            duckdb_v2_str *predicate,
                                                            duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	DUCKDB_CHECK_ARG(predicate);
	*predicate = duckdb_v2_str {nullptr, 0};
	return WithErrorHandler(err, [&]() { *predicate = Convert(Convert(info)->predicate); });
}

DUCKDB_V2_ERROR duckdb_v2_storage_delete_info_set_row_count(duckdb_v2_storage_delete_info_handle info, idx_t count,
                                                            duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(info);
	return WithErrorHandler(err, [&]() {
		if (count > idx_t(duckdb::NumericLimits<int64_t>::Maximum())) {
			throw duckdb::InvalidInputException("The row count %llu exceeds the largest BIGINT.", count);
		}
		Convert(info)->out_row_count = count;
	});
}

DUCKDB_V2_ERROR duckdb_v2_instance_register_storage_extension(duckdb_v2_instance_handle instance,
                                                              const duckdb_v2_identifier_t *name,
                                                              duckdb_v2_storage_extension_handle storage,
                                                              duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(instance);
	DUCKDB_CHECK_ARG(name);
	DUCKDB_CHECK_ARG(storage);
	return WithErrorHandler(err, [&]() {
		auto &db = *Convert(instance)->GetDatabase().instance;
		Convert(storage)->Register(db, duckdb::string(ConvertIdentifierName(name)));
	});
}

DUCKDB_V2_ERROR duckdb_v2_extension_register_storage_extension(duckdb_v2_extension_handle extension,
                                                               const duckdb_v2_identifier_t *name,
                                                               duckdb_v2_storage_extension_handle storage,
                                                               duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(extension);
	DUCKDB_CHECK_ARG(name);
	DUCKDB_CHECK_ARG(storage);
	return WithErrorHandler(err, [&]() {
		auto &db = GetExtensionLoader(extension).GetDatabaseInstance();
		Convert(storage)->Register(db, duckdb::string(ConvertIdentifierName(name)));
	});
}

DUCKDB_V2_ERROR duckdb_v2_storage_extension_destroy(duckdb_v2_storage_extension_handle *storage) {
	return WithErrorHandler(nullptr, [&]() {
		if (!storage) {
			return;
		}
		if (*storage) {
			delete Convert(*storage);
			*storage = nullptr;
		}
	});
}

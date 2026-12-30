#include "automatio_api.hpp"

#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"

#include <chrono>
#include <thread>

namespace duckdb {

static constexpr idx_t TASKS_AT_ONCE = 5;
static constexpr idx_t SECONDS_BETWEEN_LOOKS = 3;

static idx_t GetNumber(ClientContext &context, const char *name) {
	Value value;
	context.TryGetCurrentSetting(name, value);
	return value.GetValue<uint64_t>();
}

static bool ProblemsAreNull(ClientContext &context) {
	Value value;
	context.TryGetCurrentSetting("automatio_errors", value);
	return value.ToString() == "null";
}

static shared_ptr<AutomatioQueryState> GetQueryState(ClientContext &context) {
	return context.registered_state->GetOrCreate<AutomatioQueryState>("automatio");
}

static LogicalType SearchResultType() {
	return LogicalType::STRUCT({{"position", LogicalType::INTEGER},
	                            {"title", LogicalType::VARCHAR},
	                            {"url", LogicalType::VARCHAR},
	                            {"description", LogicalType::VARCHAR},
	                            {"date", LogicalType::VARCHAR}});
}

static LogicalType TaskType() {
	return LogicalType::STRUCT({{"status", LogicalType::VARCHAR},
	                            {"result", LogicalType::VARCHAR},
	                            {"note", LogicalType::VARCHAR},
	                            {"credits_spent", LogicalType::DOUBLE}});
}

//===--------------------------------------------------------------------===//
// The work of one chunk of rows
//===--------------------------------------------------------------------===//

//! The different inputs of a chunk and the rows that hold them
struct Work {
	vector<string> arguments;
	vector<idx_t> rows;
};

static string WorkKey(const string &function, const vector<string> &arguments) {
	auto key = function;
	for (auto &argument : arguments) {
		key += '\0';
		key += argument;
	}
	return key;
}

//! Collects the inputs that still need a call. A row with a NULL in the first argument stays NULL and costs nothing.
static vector<Work> CollectWork(DataChunk &args, const string &function, AutomatioQueryState &query, Vector &result) {
	vector<Work> work;
	unordered_map<string, idx_t> positions;
	for (idx_t row = 0; row < args.size(); row++) {
		vector<string> arguments;
		for (idx_t col = 0; col < args.ColumnCount(); col++) {
			auto value = args.data[col].GetValue(row);
			arguments.push_back(value.IsNull() ? string() : value.ToString());
			if (col == 0 && value.IsNull()) {
				break;
			}
		}
		if (arguments.size() < args.ColumnCount()) {
			result.SetValue(row, Value(result.GetType()));
			continue;
		}
		StringUtil::Trim(arguments[0]);
		if (arguments[0].empty()) {
			throw InvalidInputException("%s: the first argument is empty", function);
		}
		auto key = WorkKey(function, arguments);
		auto known = query.results.find(key);
		if (known != query.results.end()) {
			result.SetValue(row, known->second);
			continue;
		}
		auto position = positions.find(key);
		if (position == positions.end()) {
			position = positions.emplace(key, work.size()).first;
			work.push_back({std::move(arguments), {}});
		}
		work[position->second].rows.push_back(row);
	}
	return work;
}

//! Refuses before the first call of a chunk is made, so nothing is paid for a query that asks for too much
static void Reserve(ClientContext &context, idx_t &used, idx_t wanted, const char *setting, const char *what) {
	auto limit = GetNumber(context, setting);
	if (used + wanted > limit) {
		throw InvalidInputException("This query needs %llu %s or more, and %s allows %llu. Run it on fewer rows, or "
		                            "raise the limit with SET %s = %llu",
		                            used + wanted, what, setting, limit, setting, used + wanted);
	}
	used += wanted;
}

static void Finish(AutomatioQueryState &query, const string &function, const Work &work, const Value &value,
                   Vector &result) {
	query.results[WorkKey(function, work.arguments)] = value;
	for (auto row : work.rows) {
		result.SetValue(row, value);
	}
}

typedef Value (*single_call_t)(AutomatioApi &api, const vector<string> &arguments);

static Value NullOrThrow(const string &function, const string &input, const RowProblem &problem, bool give_null,
                         const LogicalType &type) {
	if (give_null) {
		return Value(type);
	}
	throw InvalidInputException("%s: %s (%s). SET automatio_errors = 'null' gives NULL for such a row", function,
	                            string(problem.what()), input);
}

//! A function that makes one call per input
static scalar_function_t SingleCallFunction(const string &function, single_call_t call, bool starts_task) {
	return [=](DataChunk &args, ExpressionState &state, Vector &result) {
		auto &context = state.GetContext();
		result.SetVectorType(VectorType::FLAT_VECTOR);
		auto query = GetQueryState(context);
		lock_guard<mutex> guard(query->lock);
		auto work = CollectWork(args, function, *query, result);
		if (work.empty()) {
			return;
		}
		AutomatioApi api(context);
		if (starts_task) {
			Reserve(context, query->tasks, work.size(), "automatio_max_tasks", "agent tasks");
		} else {
			Reserve(context, query->calls, work.size(), "automatio_max_calls", "calls");
		}
		auto give_null = ProblemsAreNull(context);
		for (auto &item : work) {
			Value value;
			try {
				value = call(api, item.arguments);
			} catch (const RowProblem &problem) {
				value = NullOrThrow(function, item.arguments[0], problem, give_null, result.GetType());
			}
			Finish(*query, function, item, value, result);
		}
	};
}

static Value TextOrNull(const string &text) {
	return text.empty() ? Value(LogicalType::VARCHAR) : Value(text);
}

static Value SearchCall(AutomatioApi &api, const vector<string> &arguments) {
	vector<Value> rows;
	for (auto &found : api.Search(arguments[0], arguments[1], arguments[2])) {
		rows.push_back(Value::STRUCT(SearchResultType(),
		                             {Value::INTEGER(static_cast<int32_t>(rows.size() + 1)), TextOrNull(found.title),
		                              TextOrNull(found.url), TextOrNull(found.description), TextOrNull(found.date)}));
	}
	return Value::LIST(SearchResultType(), std::move(rows));
}

static string WebAddress(const string &text) {
	return StringUtil::Contains(text, "://") ? text : "https://" + text;
}

static Value ReadCall(AutomatioApi &api, const vector<string> &arguments) {
	return Value(api.Read(WebAddress(arguments[0])));
}

static Value ScreenshotCall(AutomatioApi &api, const vector<string> &arguments) {
	return Value(api.Screenshot(WebAddress(arguments[0])));
}

static Value StartCall(AutomatioApi &api, const vector<string> &arguments) {
	return Value(api.StartTask(arguments[0], arguments[1]));
}

//! Looks at tasks. It costs nothing and the answer changes, so nothing is counted or kept.
static void TaskFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &context = state.GetContext();
	result.SetVectorType(VectorType::FLAT_VECTOR);
	unique_ptr<AutomatioApi> api;
	auto give_null = ProblemsAreNull(context);
	for (idx_t row = 0; row < args.size(); row++) {
		auto id = args.data[0].GetValue(row);
		if (id.IsNull()) {
			result.SetValue(row, Value(result.GetType()));
			continue;
		}
		if (!api) {
			api = make_uniq<AutomatioApi>(context);
		}
		Value value;
		try {
			auto task = api->GetTask(id.ToString());
			value = Value::STRUCT(TaskType(), {Value(task.status), task.result.DefaultCastAs(LogicalType::VARCHAR),
			                                   task.note.DefaultCastAs(LogicalType::VARCHAR),
			                                   task.credits_spent.DefaultCastAs(LogicalType::DOUBLE)});
		} catch (const RowProblem &problem) {
			value = NullOrThrow("automatio_task", id.ToString(), problem, give_null, result.GetType());
		}
		result.SetValue(row, value);
	}
}

static void Pause(ClientContext &context, idx_t seconds) {
	for (idx_t i = 0; i < seconds * 10; i++) {
		context.BlockingInterruptCheck();
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
	}
}

//! Starts the tasks of a chunk, a few at a time, and waits for their answers
static void AskFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	static const string FUNCTION = "automatio_ask";
	auto &context = state.GetContext();
	result.SetVectorType(VectorType::FLAT_VECTOR);
	auto query = GetQueryState(context);
	lock_guard<mutex> guard(query->lock);
	auto work = CollectWork(args, FUNCTION, *query, result);
	if (work.empty()) {
		return;
	}
	AutomatioApi api(context);
	Reserve(context, query->tasks, work.size(), "automatio_max_tasks", "agent tasks");
	auto give_null = ProblemsAreNull(context);
	auto wait = std::chrono::seconds(GetNumber(context, "automatio_timeout"));

	struct Running {
		idx_t work;
		string job_id;
		std::chrono::steady_clock::time_point end;
	};
	vector<Running> running;
	idx_t next = 0;
	auto finish = [&](idx_t index, const Value &value) {
		Finish(*query, FUNCTION, work[index], value, result);
	};
	auto problem = [&](idx_t index, const RowProblem &reason) {
		finish(index, NullOrThrow(FUNCTION, work[index].arguments[0], reason, give_null, result.GetType()));
	};

	while (next < work.size() || !running.empty()) {
		while (next < work.size() && running.size() < TASKS_AT_ONCE) {
			auto index = next++;
			try {
				auto job_id = api.StartTask(work[index].arguments[0], work[index].arguments[1]);
				running.push_back({index, job_id, std::chrono::steady_clock::now() + wait});
			} catch (const RowProblem &reason) {
				problem(index, reason);
			}
		}
		if (running.empty()) {
			continue;
		}
		Pause(context, SECONDS_BETWEEN_LOOKS);
		vector<Running> still_running;
		for (auto &entry : running) {
			try {
				auto task = api.GetTask(entry.job_id);
				if (task.status == "completed" && !task.result.IsNull()) {
					finish(entry.work, task.result);
				} else if (task.status != "running") {
					throw RowProblem((task.note.IsNull() ? "The task has no answer." : task.note.ToString()) +
					                 " Task " + entry.job_id);
				} else if (std::chrono::steady_clock::now() >= entry.end) {
					throw RowProblem("the agent still works on task " + entry.job_id +
					                 ". Get its answer later with SELECT automatio_task('" + entry.job_id + "')");
				} else {
					still_running.push_back(entry);
				}
			} catch (const RowProblem &reason) {
				problem(entry.work, reason);
			}
		}
		running = std::move(still_running);
	}
}

//===--------------------------------------------------------------------===//
// FROM automatio_search(...)
//===--------------------------------------------------------------------===//
struct SearchBindData : public TableFunctionData {
	vector<string> arguments;
};

struct SearchState : public GlobalTableFunctionState {
	vector<Value> rows;
	idx_t offset = 0;
	bool searched = false;
};

static unique_ptr<FunctionData> SearchBind(ClientContext &, TableFunctionBindInput &input,
                                           vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto bind_data = make_uniq<SearchBindData>();
	auto query = input.inputs[0].IsNull() ? string() : input.inputs[0].ToString();
	StringUtil::Trim(query);
	if (query.empty()) {
		throw BinderException("automatio_search: the search is empty");
	}
	bind_data->arguments = {query, "", ""};
	for (auto &parameter : input.named_parameters) {
		if (!parameter.second.IsNull()) {
			bind_data->arguments[parameter.first == "country" ? 1 : 2] = parameter.second.ToString();
		}
	}
	auto type = SearchResultType();
	for (auto &child : StructType::GetChildTypes(type)) {
		names.emplace_back(child.first);
		return_types.push_back(child.second);
	}
	return std::move(bind_data);
}

static unique_ptr<GlobalTableFunctionState> SearchInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<SearchState>();
}

static void SearchFunction(ClientContext &context, TableFunctionInput &data, DataChunk &output) {
	auto &state = data.global_state->Cast<SearchState>();
	if (!state.searched) {
		state.searched = true;
		auto &arguments = data.bind_data->Cast<SearchBindData>().arguments;
		auto query = GetQueryState(context);
		lock_guard<mutex> guard(query->lock);
		auto key = WorkKey("automatio_search", arguments);
		auto known = query->results.find(key);
		if (known == query->results.end()) {
			AutomatioApi api(context);
			Reserve(context, query->calls, 1, "automatio_max_calls", "calls");
			Value found;
			try {
				found = SearchCall(api, arguments);
			} catch (const RowProblem &problem) {
				found = NullOrThrow("automatio_search", arguments[0], problem, ProblemsAreNull(context),
				                    LogicalType::LIST(SearchResultType()));
			}
			known = query->results.emplace(key, found).first;
		}
		if (!known->second.IsNull()) {
			state.rows = ListValue::GetChildren(known->second);
		}
	}
	idx_t count = 0;
	for (; count < STANDARD_VECTOR_SIZE && state.offset < state.rows.size(); count++, state.offset++) {
		auto &fields = StructValue::GetChildren(state.rows[state.offset]);
		for (idx_t col = 0; col < output.ColumnCount(); col++) {
			output.SetValue(col, count, fields[col]);
		}
	}
	output.SetCardinality(count);
}

//===--------------------------------------------------------------------===//
// Registration
//===--------------------------------------------------------------------===//
static void Register(ExtensionLoader &loader, const string &name, vector<FunctionParameter> parameters,
                     const LogicalType &return_type, scalar_function_t callback, const string &description,
                     const string &example) {
	FunctionDescription text;
	for (auto &parameter : parameters) {
		text.parameter_types.push_back(parameter.GetType());
		text.parameter_names.push_back(parameter.GetName().GetIdentifierName());
	}
	text.description = description;
	text.examples.push_back(example);
	text.categories.push_back("web");

	ScalarFunction function(Identifier(name), FunctionSignature(std::move(parameters), return_type),
	                        std::move(callback));
	// Volatile: a call costs credits, so it runs when the query runs and never while it is planned (EXPLAIN)
	function.SetVolatile();
	function.SetFallible();
	function.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);

	CreateScalarFunctionInfo info(std::move(function));
	info.descriptions.push_back(std::move(text));
	loader.RegisterFunction(std::move(info));
}

static FunctionParameter Required(const char *name) {
	return FunctionParameter(name, LogicalType::VARCHAR);
}

static FunctionParameter Optional(const char *name) {
	return FunctionParameter(name, LogicalType::VARCHAR, Value(LogicalType::VARCHAR));
}

void RegisterAutomatioFunctions(ExtensionLoader &loader) {
	Register(loader, "automatio_search", {Required("query"), Optional("country"), Optional("language")},
	         LogicalType::LIST(SearchResultType()), SingleCallFunction("automatio_search", SearchCall, false),
	         "Searches the web and returns the pages found as a list",
	         "automatio_search('used desk lamps', country := 'de')");
	Register(loader, "automatio_read", {Required("url")}, LogicalType::VARCHAR,
	         SingleCallFunction("automatio_read", ReadCall, false), "Returns the text of a web page as Markdown",
	         "automatio_read('https://duckdb.org/why_duckdb')");
	Register(loader, "automatio_screenshot", {Required("url")}, LogicalType::VARCHAR,
	         SingleCallFunction("automatio_screenshot", ScreenshotCall, false),
	         "Takes a picture of a web page and returns its address", "automatio_screenshot('https://duckdb.org')");
	Register(loader, "automatio_ask", {Required("question"), Optional("model")}, LogicalType::VARCHAR, AskFunction,
	         "Gives the Automatio agent a question and waits for the answer",
	         "automatio_ask('In which year was DuckDB first released?')");
	Register(loader, "automatio_start", {Required("goal"), Optional("model")}, LogicalType::VARCHAR,
	         SingleCallFunction("automatio_start", StartCall, true),
	         "Starts a task of the Automatio agent and returns its id at once",
	         "automatio_start('Compare the prices of three note apps')");
	Register(loader, "automatio_task", {Required("id")}, TaskType(), TaskFunction,
	         "Returns the state and the answer of a task of the Automatio agent", "automatio_task('id of the task')");

	TableFunction search("automatio_search", {LogicalType::VARCHAR}, SearchFunction, SearchBind, SearchInit);
	search.GetSignature().AddKeywordOnly("country", LogicalType::VARCHAR, Value(LogicalType::VARCHAR));
	search.GetSignature().AddKeywordOnly("language", LogicalType::VARCHAR, Value(LogicalType::VARCHAR));
	loader.RegisterFunction(search);
}

} // namespace duckdb

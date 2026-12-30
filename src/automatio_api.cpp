#include "automatio_api.hpp"

#include "duckdb/common/types/uuid.hpp"
#include "duckdb/main/extension_helper.hpp"
#include "duckdb/main/http/http_util.hpp"
#include "duckdb/main/secret/secret_manager.hpp"
#include "yyjson.hpp"

using namespace duckdb_yyjson; // NOLINT

namespace duckdb {

static constexpr const char *SERVICE_URL = "https://automatio.ai";
static constexpr uint64_t REQUEST_TIMEOUT_SECONDS = 120;

void AutomatioQueryState::QueryEnd() {
	lock_guard<mutex> guard(lock);
	results.clear();
	calls = 0;
	tasks = 0;
}

//===--------------------------------------------------------------------===//
// Secret
//===--------------------------------------------------------------------===//
//! The tests talk to a stand-in on this computer. No other address gets the key.
static bool IsLocalUrl(const string &url) {
	const string local = "http://127.0.0.1:";
	return StringUtil::StartsWith(url, local) && url.find_first_not_of("0123456789", local.size()) == string::npos;
}

static unique_ptr<BaseSecret> CreateAutomatioSecret(ClientContext &, CreateSecretInput &input) {
	auto secret = make_uniq<KeyValueSecret>(input.scope, "automatio", "config", input.name);
	secret->TrySetValue("api_key", input);
	secret->TrySetValue("api_url", input);
	secret->redact_keys = {"api_key"};

	Value value;
	if (!secret->TryGetValue("api_key", value) || value.IsNull() || value.ToString().empty()) {
		throw InvalidInputException("An automatio secret needs API_KEY. Make a key at "
		                            "https://automatio.ai/integrations?tab=api-keys");
	}
	if (secret->TryGetValue("api_url", value) && !IsLocalUrl(value.ToString())) {
		throw InvalidInputException("API_URL is for tests: http://127.0.0.1 with a port");
	}
	return std::move(secret);
}

void RegisterAutomatioSecret(ExtensionLoader &loader) {
	SecretType type;
	type.name = "automatio";
	type.deserializer = KeyValueSecret::Deserialize<KeyValueSecret>;
	type.default_provider = "config";
	loader.RegisterSecretType(type);

	CreateSecretFunction function = {"automatio", "config", CreateAutomatioSecret, {}};
	function.named_parameters["api_key"] = LogicalType::VARCHAR;
	function.named_parameters["api_url"] = LogicalType::VARCHAR;
	loader.RegisterFunction(std::move(function));
}

AutomatioApi::AutomatioApi(ClientContext &context_p) : context(context_p), base_url(SERVICE_URL) {
	auto match = SecretManager::Get(context).LookupSecret(CatalogTransaction::GetSystemCatalogTransaction(context),
	                                                      SERVICE_URL, "automatio");
	if (!match.HasMatch()) {
		throw InvalidConfigurationException(
		    "No Automatio API key. Make a key at https://automatio.ai/integrations?tab=api-keys and run "
		    "CREATE SECRET (TYPE automatio, API_KEY 'your key')");
	}
	auto &secret = dynamic_cast<const KeyValueSecret &>(match.GetSecret());
	Value value;
	secret.TryGetValue("api_key", value);
	api_key = value.ToString();
	if (secret.TryGetValue("api_url", value) && !value.IsNull()) {
		base_url = value.ToString();
	}
}

//===--------------------------------------------------------------------===//
// JSON
//===--------------------------------------------------------------------===//
namespace {

struct JsonDocument {
	explicit JsonDocument(const string &text) : doc(yyjson_read(text.c_str(), text.size(), 0)) {
	}
	~JsonDocument() {
		yyjson_doc_free(doc);
	}
	JsonDocument(const JsonDocument &) = delete;
	JsonDocument &operator=(const JsonDocument &) = delete;

	yyjson_val *Root() const {
		return yyjson_doc_get_root(doc);
	}

	yyjson_doc *doc;
};

struct JsonBody {
	JsonBody() : doc(yyjson_mut_doc_new(nullptr)), root(yyjson_mut_obj(doc)) {
		yyjson_mut_doc_set_root(doc, root);
	}
	~JsonBody() {
		yyjson_mut_doc_free(doc);
	}
	JsonBody(const JsonBody &) = delete;
	JsonBody &operator=(const JsonBody &) = delete;

	JsonBody &Add(const char *key, const string &value) {
		if (!value.empty()) {
			yyjson_mut_obj_add_strncpy(doc, root, key, value.c_str(), value.size());
		}
		return *this;
	}
	string ToString() const {
		size_t size = 0;
		auto text = yyjson_mut_write(doc, 0, &size);
		if (!text) {
			throw InvalidInputException("Automatio: the text is not valid UTF-8");
		}
		string result(text, size);
		free(text);
		return result;
	}

	yyjson_mut_doc *doc;
	yyjson_mut_val *root;
};

} // namespace

static string GetText(yyjson_val *object, const char *key) {
	auto value = yyjson_obj_get(object, key);
	return yyjson_is_str(value) ? string(yyjson_get_str(value), yyjson_get_len(value)) : string();
}

static string RequireText(yyjson_val *object, const char *key) {
	auto value = yyjson_obj_get(object, key);
	if (!yyjson_is_str(value)) {
		throw IOException("Automatio: the answer of the service has no \"%s\"", key);
	}
	return string(yyjson_get_str(value), yyjson_get_len(value));
}

//===--------------------------------------------------------------------===//
// Requests
//===--------------------------------------------------------------------===//
string AutomatioApi::Send(const string &route, optional_ptr<const string> body, bool repeatable) {
	context.InterruptCheck();
	auto &db = DatabaseInstance::GetDatabase(context);
	// DuckDB's own client has no TLS. httpfs has.
	ExtensionHelper::AutoLoadExtension(context, "httpfs");

	auto url = base_url + "/api/v1" + route;
	auto &http = HTTPUtil::Get(db);
	auto params = http.InitializeParameters(context, url);
	params->timeout = REQUEST_TIMEOUT_SECONDS;
	params->follow_location = false; // the key goes to one host only
	if (StringUtil::StartsWith(url, "https://")) {
		params->RequireServerCertificateVerification();
	}
	if (!repeatable) {
		params->retries = 0; // a search that was sent two times is paid two times
	}

	HTTPHeaders headers(db);
	headers.Insert("Authorization", "Bearer " + api_key);

	string answer;
	unique_ptr<HTTPResponse> response;
	if (body) {
		headers.Insert("Content-Type", "application/json");
		PostRequestInfo request(url, headers, *params, const_data_ptr_cast(body->c_str()), body->size());
		request.try_request = true;
		response = http.Request(request);
		answer = request.buffer_out.empty() ? response->body : request.buffer_out;
	} else {
		GetRequestInfo request(
		    url, headers, *params, [](const HTTPResponse &) { return true; },
		    [&](const_data_ptr_t data, idx_t size) {
			    answer.append(const_char_ptr_cast(data), size);
			    return true;
		    });
		request.try_request = true;
		response = http.Request(request);
		if (answer.empty()) {
			answer = response->body;
		}
	}
	context.InterruptCheck();

	if (response->HasRequestError()) {
		throw IOException("Automatio: could not reach %s: %s", base_url, response->GetRequestError());
	}
	auto code = static_cast<int>(response->status);
	JsonDocument json(answer);
	if (code >= 200 && code < 300 && json.Root()) {
		return answer;
	}

	auto message = GetText(json.Root(), "error");
	if (message.empty()) {
		message = "the service answered " + to_string(code);
	}
	auto action = GetText(yyjson_obj_get(json.Root(), "remedy"), "action");
	if (!action.empty()) {
		message += " " + action;
	}
	if (code == 401 || code == 402 || code == 403) {
		throw InvalidInputException("Automatio: %s", message);
	}
	if (code == 429 || code >= 500 || code < 400) {
		throw IOException("Automatio: %s", message);
	}
	throw RowProblem(message);
}

string AutomatioApi::Post(const string &route, const string &body, bool repeatable) {
	return Send(route, &body, repeatable);
}

string AutomatioApi::Get(const string &route) {
	return Send(route, nullptr, true);
}

vector<SearchResult> AutomatioApi::Search(const string &query, const string &country, const string &language) {
	JsonBody body;
	body.Add("query", query).Add("country", country).Add("language", language);
	JsonDocument answer(Post("/tools/web_search", body.ToString(), false));
	auto items = yyjson_obj_get(yyjson_obj_get(answer.Root(), "data"), "results");
	if (!yyjson_is_arr(items)) {
		throw IOException("Automatio: the answer of the service has no \"results\"");
	}
	vector<SearchResult> results;
	yyjson_arr_iter iter;
	yyjson_arr_iter_init(items, &iter);
	while (auto item = yyjson_arr_iter_next(&iter)) {
		results.push_back(
		    {GetText(item, "title"), GetText(item, "url"), GetText(item, "description"), GetText(item, "date")});
	}
	return results;
}

string AutomatioApi::Read(const string &url) {
	JsonBody body;
	JsonDocument answer(Post("/tools/web_read_url", body.Add("url", url).ToString(), false));
	return RequireText(yyjson_obj_get(answer.Root(), "data"), "content");
}

string AutomatioApi::Screenshot(const string &url) {
	JsonBody body;
	JsonDocument answer(Post("/tools/web_screenshot", body.Add("url", url).ToString(), false));
	return RequireText(yyjson_obj_get(answer.Root(), "data"), "screenshotUrl");
}

string AutomatioApi::StartTask(const string &goal, const string &model) {
	JsonBody body;
	body.Add("goal", goal).Add("model", model);
	// The same key in a repeated request gives the same task, so this one may be sent again
	body.Add("idempotencyKey", "duckdb-" + UUID::ToString(UUID::GenerateRandomUUID()));
	JsonDocument answer(Post("/agent", body.ToString(), true));
	return RequireText(answer.Root(), "jobId");
}

AgentTask AutomatioApi::GetTask(const string &job_id) {
	for (auto c : job_id) {
		if (!StringUtil::CharacterIsAlphaNumeric(c) && c != '-' && c != '_') {
			throw RowProblem("this is not the id of a task: " + job_id);
		}
	}
	JsonDocument answer(Get("/agent/" + job_id));
	auto root = answer.Root();
	AgentTask task;
	task.status = RequireText(root, "status");
	auto result = yyjson_obj_get(root, "result");
	if (yyjson_is_str(result)) {
		task.result = Value(GetText(root, "result"));
	}
	auto credits = yyjson_obj_get(root, "creditsSpent");
	if (yyjson_is_num(credits)) {
		task.credits_spent = Value::DOUBLE(yyjson_get_num(credits));
	}

	auto withheld = yyjson_obj_get(root, "resultWithheld");
	auto stopped = yyjson_obj_get(root, "stoppedEarly");
	if (withheld && !yyjson_is_null(withheld) && !yyjson_is_false(withheld)) {
		task.result = Value(LogicalType::VARCHAR);
		task.note = Value("The answer uses private data. Read it in your chats at automatio.ai.");
	} else if (task.status == "awaiting_input") {
		task.note = Value("The agent has a question for you. Answer it in your chats at automatio.ai.");
	} else if (task.status == "failed" || task.status == "cancelled") {
		auto error = GetText(root, "error");
		task.note = Value(error.empty() ? "The task " + task.status + "." : error);
	} else if (stopped && !yyjson_is_null(stopped) && !yyjson_is_false(stopped)) {
		auto reason = yyjson_is_str(stopped) ? GetText(root, "stoppedEarly") : string("limit");
		task.note = Value("The agent stopped before it was finished: " + reason);
	}
	return task;
}

} // namespace duckdb

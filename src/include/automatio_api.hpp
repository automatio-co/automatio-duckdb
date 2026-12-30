#pragma once

#include "duckdb.hpp"
#include "duckdb/main/client_context_state.hpp"

namespace duckdb {

//! One web search result
struct SearchResult {
	string title;
	string url;
	string description;
	string date;
};

//! What the service says about a task of the agent
struct AgentTask {
	string status;
	Value result;
	Value note;
	Value credits_spent;
};

//! A problem with one row (a page that does not open, a task that failed). With SET automatio_errors = 'null' the row
//! gets NULL. A problem with the key, the credits or the connection is an InvalidInputException or IOException and
//! always ends the query.
class RowProblem : public std::runtime_error {
public:
	explicit RowProblem(const string &message) : std::runtime_error(message) {
	}
};

//! Results and counts of the running query. The same input is sent one time per query, however many rows hold it.
class AutomatioQueryState : public ClientContextState {
public:
	void QueryEnd() override;

	mutex lock;
	unordered_map<string, Value> results;
	idx_t calls = 0;
	idx_t tasks = 0;
};

//! The Automatio API for one query. Every call goes through DuckDB's own HTTP layer, so its proxy, certificate and
//! enable_external_access settings apply.
class AutomatioApi {
public:
	explicit AutomatioApi(ClientContext &context);

	vector<SearchResult> Search(const string &query, const string &country, const string &language);
	string Read(const string &url);
	string Screenshot(const string &url);
	string StartTask(const string &goal, const string &model);
	AgentTask GetTask(const string &job_id);

private:
	string Post(const string &route, const string &body, bool repeatable);
	string Get(const string &route);
	string Send(const string &route, optional_ptr<const string> body, bool repeatable);

	ClientContext &context;
	string base_url;
	string api_key;
};

void RegisterAutomatioSecret(ExtensionLoader &loader);
void RegisterAutomatioFunctions(ExtensionLoader &loader);

} // namespace duckdb

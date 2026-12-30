#define DUCKDB_EXTENSION_MAIN

#include "automatio_extension.hpp"

#include "automatio_api.hpp"
#include "duckdb/main/config.hpp"

namespace duckdb {

static void CheckErrorsSetting(ClientContext &, SetScope, Value &parameter) {
	auto value = StringUtil::Lower(parameter.ToString());
	if (value != "fail" && value != "null") {
		throw InvalidInputException("automatio_errors is 'fail' or 'null'");
	}
	parameter = Value(value);
}

static void LoadInternal(ExtensionLoader &loader) {
	loader.SetDescription("Search the web, read pages, take screenshots and ask the Automatio AI agent from SQL");

	auto &config = DBConfig::GetConfig(loader.GetDatabaseInstance());
	config.AddExtensionOption("automatio_max_calls", "Most searches, page reads and screenshots one query may pay for",
	                          LogicalType::UBIGINT, Value::UBIGINT(100));
	config.AddExtensionOption("automatio_max_tasks", "Most agent tasks one query may start", LogicalType::UBIGINT,
	                          Value::UBIGINT(10));
	config.AddExtensionOption("automatio_timeout", "Seconds automatio_ask waits for the agent", LogicalType::UBIGINT,
	                          Value::UBIGINT(600));
	config.AddExtensionOption("automatio_errors",
	                          "What a row with a problem does: 'fail' ends the query, 'null' gives NULL",
	                          LogicalType::VARCHAR, Value("fail"), CheckErrorsSetting);

	RegisterAutomatioSecret(loader);
	RegisterAutomatioFunctions(loader);
}

void AutomatioExtension::Load(ExtensionLoader &loader) {
	LoadInternal(loader);
}

std::string AutomatioExtension::Name() {
	return "automatio";
}

std::string AutomatioExtension::Version() const {
#ifdef EXT_VERSION_AUTOMATIO
	return EXT_VERSION_AUTOMATIO;
#else
	return "";
#endif
}

} // namespace duckdb

extern "C" {

DUCKDB_CPP_EXTENSION_ENTRY(automatio, loader) {
	duckdb::LoadInternal(loader);
}
}

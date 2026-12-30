# Automatio for DuckDB

Search the web, read pages, take screenshots and ask an AI agent, from SQL.

```sql
CREATE TABLE tools AS SELECT * FROM (VALUES ('DuckDB'), ('SQLite'), ('PostgreSQL')) t(name);

SELECT name, automatio_ask('In which year was ' || name || ' first released? Answer with the year only.') AS year
FROM tools;
```

```
┌────────────┬──────┐
│    name    │ year │
├────────────┼──────┤
│ DuckDB     │ 2019 │
│ SQLite     │ 2000 │
│ PostgreSQL │ 1996 │
└────────────┴──────┘
```

The agent looks things up on the web before it answers. An AI agent can be wrong: check what matters.

## Start

You need DuckDB 2.0.1 or newer and an [Automatio](https://automatio.ai) account. It is a paid service. A new account has free credits and needs no card.

1. Get the extension from the [latest build](https://github.com/automatio-co/automatio-duckdb/actions/workflows/build.yml), start `duckdb -unsigned` and run `LOAD 'automatio.duckdb_extension'`.
2. Make an API key at [automatio.ai/integrations](https://automatio.ai/integrations?tab=api-keys) and save it as a secret:

```sql
CREATE SECRET (TYPE automatio, API_KEY 'your key');
-- or read it from the environment, so that it is not in your history
CREATE SECRET (TYPE automatio, API_KEY getenv('AUTOMATIO_API_KEY'));
```

`CREATE PERSISTENT SECRET` keeps it for the next start.

## Functions

| Function | Result | Credits |
|---|---|---|
| `FROM automatio_search(query, country := 'de', language := 'de')` | a table: `position`, `title`, `url`, `description`, `date` | 1 |
| `automatio_search(query, country, language)` | the same as a list, for every row of a table | 1 |
| `automatio_read(url)` | the text of a page, as Markdown | 1 |
| `automatio_screenshot(url)` | the address of a picture of the page | 2 |
| `automatio_ask(question, model := '…')` | the answer of the agent. It waits. | by the work |
| `automatio_start(goal, model := '…')` | the id of a task that goes on without you | by the work |
| `automatio_task(id)` | `status`, `result`, `note`, `credits_spent` of a task | free |

```sql
-- The three first pages for every product
SELECT name, unnest(automatio_search(name || ' review')[:3], recursive := true) FROM products;

-- Long work: start it, look at it later, from any session
CREATE TABLE jobs AS SELECT name, automatio_start('Write a short profile of ' || name) AS id FROM companies;
SELECT name, unnest(automatio_task(id)) FROM jobs;
```

## What a query costs

Every call costs credits of your account, so the extension is careful with them:

- The same input is sent one time per query, however many rows hold it. The next query sends it again. Keep results with `CREATE TABLE … AS`.
- `EXPLAIN`, `PREPARE` and `CREATE VIEW` call nothing. `NULL` gives `NULL` and calls nothing.
- A query that needs more than 100 calls or 10 agent tasks stops before the calls that go over the limit.

| Setting | Default | |
|---|---|---|
| `automatio_max_calls` | 100 | searches, pages and screenshots of one query |
| `automatio_max_tasks` | 10 | agent tasks of one query |
| `automatio_timeout` | 600 | seconds `automatio_ask` waits for each answer. The task goes on after that and the message holds its id. |
| `automatio_errors` | `'fail'` | `'null'` gives `NULL` for a page that does not open or a task without an answer, and goes on. A problem with the key, the credits or the connection always stops the query. |

Put a filter in a subquery with `LIMIT` first when you try a query on a big table.

## Where your data goes

What you pass to a function goes to automatio.ai over HTTPS with your key, and nothing else does. The key follows no redirect, and DuckDB shows it neither in `duckdb_secrets()` nor in its HTTP log. Requests go through DuckDB's `httpfs`, so your proxy and certificate settings and `enable_external_access` apply. [Privacy](https://automatio.ai/privacy)

## Build and test

```sh
git clone --recurse-submodules https://github.com/automatio-co/automatio-duckdb && cd automatio-duckdb
make && make test
python3 test/run.py build/release/duckdb build/release/extension/automatio/automatio.duckdb_extension
```

`test/run.py` runs every function against a stand-in for the service on your computer. It needs no account. The extension is not built for WebAssembly, because its functions wait for the network.

MIT license. Questions: [issues](https://github.com/automatio-co/automatio-duckdb/issues) or support@automatio.ai

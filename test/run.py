"""Runs the extension in the released DuckDB against a stand-in for the Automatio API.

    python3 test/run.py <duckdb program> <automatio.duckdb_extension>
"""

import json
import os
import pathlib
import signal
import subprocess
import sys
import tempfile
import time
import unittest

HERE = pathlib.Path(__file__).parent
DUCKDB, EXTENSION = sys.argv[1], str(pathlib.Path(sys.argv[2]).resolve())
PORT = 8791
LOG = pathlib.Path(tempfile.mkdtemp()) / "calls.log"


def start(sql, key="test-key", url=f"http://127.0.0.1:{PORT}"):
    LOG.write_text("")
    before = f"LOAD '{EXTENSION}'; CREATE SECRET (TYPE automatio, API_KEY '{key}', API_URL '{url}');"
    return subprocess.Popen(
        [DUCKDB, "-no-agent", "-unsigned", "-json", "-bail", "-init", os.devnull, "-cmd", before, "-c", sql],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        encoding="utf-8",
    )


def run(sql, **options):
    """Returns the rows of the last statement, or the error text"""
    process = start(sql, **options)
    out, err = process.communicate(timeout=120)
    if process.returncode:
        return err
    decoder, rows, out = json.JSONDecoder(), None, out.strip()
    while out.startswith("["):
        rows, end = decoder.raw_decode(out)
        out = out[end:].strip()
    return rows


def calls(route=""):
    entries = [json.loads(line) for line in LOG.read_text(encoding="utf-8").splitlines()]
    return [entry for entry in entries if entry[1].startswith("/api/v1" + route)]


class Extension(unittest.TestCase):
    def test_search_as_a_table(self):
        rows = run("FROM automatio_search('desk lamps', country := 'de', language := 'de') WHERE position <= 2")
        self.assertEqual([row["url"] for row in rows], ["https://example.com/1", "https://example.com/2"])
        self.assertEqual(rows[0]["description"], 'Text 1 with "quotes" and ünï')
        self.assertEqual(calls()[0][2], {"query": "desk lamps", "country": "de", "language": "de"})
        self.assertEqual(run("SELECT count(*) AS n FROM automatio_search('desk lamps')"), [{"n": 8}])
        self.assertEqual(
            run("SELECT url FROM automatio_search('x') ORDER BY position DESC LIMIT 1"),
            [{"url": "https://example.com/8"}],
        )

    def test_search_for_every_row(self):
        rows = run("SELECT q, unnest(automatio_search(q)[:2], recursive := true) FROM (VALUES ('a'), ('b')) t(q)")
        self.assertEqual(
            [(row["q"], row["title"]) for row in rows],
            [("a", "Result 1 for a"), ("a", "Result 2 for a"), ("b", "Result 1 for b"), ("b", "Result 2 for b")],
        )

    def test_read_and_screenshot(self):
        rows = run(
            "SELECT automatio_read('example.com') AS text, automatio_screenshot('https://example.com') AS picture"
        )
        self.assertEqual(
            rows, [{"text": "# Example\n\nText of the page.", "picture": f"http://127.0.0.1:{PORT}/shot.png"}]
        )
        self.assertEqual(calls("/tools/web_read_url")[0][2], {"url": "https://example.com"})

    def test_text_with_quotes_and_umlauts_arrives_as_written(self):
        run("""SELECT automatio_ask('He said "ünï" \\ and ''no'' 🦆' || chr(10) || 'line 2', model := 'some/model')""")
        body = calls("/agent")[0][2]
        self.assertEqual((body["goal"], body["model"]), ("He said \"ünï\" \\ and 'no' 🦆\nline 2", "some/model"))

    def test_the_same_input_is_paid_one_time_in_a_query(self):
        rows = run("SELECT count(automatio_read('example.com/' || (i % 3))) AS n FROM range(5000) t(i)")
        self.assertEqual((rows, len(calls())), ([{"n": 5000}], 3))

    def test_null_gives_null_and_calls_nothing(self):
        rows = run(
            "SELECT automatio_read(u) IS NULL AS a, automatio_ask(u) IS NULL AS b, automatio_search(u) IS NULL AS c FROM (VALUES (NULL::VARCHAR), (NULL)) t(u)"
        )
        self.assertEqual((rows, calls()), ([{"a": True, "b": True, "c": True}] * 2, []))

    def test_the_next_query_calls_again(self):
        run("PREPARE p AS SELECT automatio_read('example.com'); EXECUTE p; EXECUTE p")
        self.assertEqual(len(calls()), 2)

    def test_explain_and_create_view_call_nothing(self):
        run(
            "EXPLAIN SELECT automatio_read('example.com'); EXPLAIN FROM automatio_search('x'); "
            "CREATE VIEW v AS SELECT automatio_ask('x'); CREATE VIEW w AS FROM automatio_search('x')"
        )
        self.assertEqual(calls(), [])

    def test_ask_runs_a_few_tasks_side_by_side(self):
        rows = run(
            "CREATE TABLE a AS SELECT i, automatio_ask('Question ' || i) AS answer FROM range(7) t(i); SELECT count(answer) AS n FROM a"
        )
        self.assertEqual(rows, [{"n": 7}])
        order = [call[0] for call in calls()]
        self.assertEqual((order[:6], order.count("POST")), (["POST"] * 5 + ["GET"], 7))

    def test_start_now_and_read_later(self):
        rows = run(
            "CREATE TABLE jobs AS SELECT automatio_start('cut short') AS id; SELECT automatio_task(id).status AS s FROM jobs; "
            "SELECT unnest(automatio_task(id)) FROM jobs"
        )
        self.assertEqual(
            rows,
            [
                {
                    "status": "completed",
                    "result": "Half.",
                    "note": "The agent stopped before it was finished: credit_limit",
                    "credits_spent": 12.5,
                }
            ],
        )

    def test_an_answer_that_was_withheld_is_not_shown(self):
        rows = run(
            "CREATE TABLE jobs AS SELECT automatio_start('private') AS id; SELECT automatio_task(id).status AS s FROM jobs; "
            "SELECT automatio_task(id).result AS r, automatio_task(id).note AS n FROM jobs"
        )
        self.assertEqual((rows[0]["r"], "private data" in rows[0]["n"]), (None, True))

    def test_problems_of_a_task(self):
        self.assertIn("The model stopped.", run("SELECT automatio_ask('please fail')"))
        self.assertIn("has a question for you", run("SELECT automatio_ask('please ask')"))
        late = run("SET automatio_timeout = 1; SELECT automatio_ask('still working')")
        self.assertRegex(late, r"SELECT automatio_task\('job-[0-9a-f]+'\)")
        self.assertIn("not the id of a task", run("SELECT automatio_task('../me')"))
        self.assertIn("Not found.", run("SELECT automatio_task('job-1')"))

    def test_a_problem_with_one_row(self):
        sql = "SELECT i, automatio_read(i) AS text FROM (VALUES ('missing.example'), ('example.com')) t(i)"
        self.assertIn("This page does not open.", run(sql))
        rows = run("SET automatio_errors = 'null'; " + sql)
        self.assertEqual([row["text"] for row in rows], [None, "# Example\n\nText of the page."])
        rows = run(
            "SET automatio_errors = 'null'; SELECT automatio_ask(q) IS NULL AS n FROM (VALUES ('please fail'), ('fine')) t(q)"
        )
        self.assertEqual([row["n"] for row in rows], [True, False])

    def test_a_problem_with_the_key_or_the_service_always_ends_the_query(self):
        for sql in ("SELECT automatio_read('example.com')", "FROM automatio_search('x')", "SELECT automatio_ask('x')"):
            for before in ("", "SET automatio_errors = 'null'; "):
                self.assertIn("This API key is not valid.", run(before + sql, key="wrong-key"))
        self.assertIn(
            "Add credits at", run("SET automatio_errors = 'null'; SELECT automatio_read('example.com')", key="poor-key")
        )
        self.assertIn("could not reach", run("SELECT automatio_read('example.com')", url="http://127.0.0.1:9"))
        self.assertIn("502", run("SET automatio_errors = 'null'; SELECT automatio_read('broken.example')"))
        self.assertEqual(len(calls()), 1, "a call that may have been paid is not sent again")

    def test_the_key_does_not_follow_a_redirect(self):
        self.assertIn("302", run("SELECT automatio_read('moved.example')"))
        self.assertEqual([call for call in LOG.read_text().splitlines() if "elsewhere" in call], [])

    def test_the_key_is_in_no_error_and_no_log(self):
        process = start(
            "CALL enable_logging('HTTP', storage := 'memory'); SELECT automatio_read('example.com'); SELECT * FROM duckdb_logs"
        )
        text = "".join(process.communicate(timeout=60))
        self.assertIn("web_read_url", text)
        self.assertNotIn("test-key", text)

    def test_no_connection_when_duckdb_may_not_open_one(self):
        self.assertIn(
            "disabled", run("LOAD httpfs; SET enable_external_access = false; SELECT automatio_read('example.com')")
        )
        self.assertEqual(calls(), [])

    def test_limits(self):
        self.assertIn("needs 101 calls", run("SELECT automatio_read('example.com/' || i) FROM range(101) t(i)"))
        self.assertEqual(calls(), [])
        self.assertIn(
            "automatio_max_calls",
            run("SET automatio_max_calls = 1; SELECT automatio_read('example.com'), automatio_search('x')"),
        )
        self.assertEqual(len(calls()), 1)
        self.assertEqual(
            run(
                "SET automatio_max_calls = 101; SELECT count(automatio_read('example.com/' || i)) AS n FROM range(101) t(i)"
            ),
            [{"n": 101}],
        )

    @unittest.skipIf(os.name == "nt", "no SIGINT for a child on Windows")
    def test_ctrl_c_stops_the_wait(self):
        process = start("SELECT automatio_ask('still working')")
        while not calls("/agent"):
            time.sleep(0.2)
        begin = time.monotonic()
        process.send_signal(signal.SIGINT)
        out, err = process.communicate(timeout=20)
        self.assertLess(time.monotonic() - begin, 3)
        self.assertNotEqual(process.returncode, 0)


if __name__ == "__main__":
    LOG.write_text("")
    server = subprocess.Popen([sys.executable, str(HERE / "mock.py"), str(PORT), str(LOG)])
    time.sleep(1)
    try:
        unittest.main(argv=sys.argv[:1], verbosity=2)
    finally:
        server.kill()

# SPDX-License-Identifier: Apache-2.0
"""Exercise concurrent publication with two independent PostgreSQL backends."""
import subprocess


def run(query):
    return subprocess.check_output(
        ["psql", "-XqAt", "-v", "ON_ERROR_STOP=1", "-c",
         "SET statement_timeout='8s'; " + query], text=True, timeout=15).strip()


before = int(run("SELECT sum(total) FROM ice_totals"))
run("INSERT INTO ice_sales VALUES(3,77)")
with subprocess.Popen(["psql", "-XqAt", "-v", "ON_ERROR_STOP=1"],
                      stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True) as writer:
    try:
        writer.stdin.write("BEGIN; SET statement_timeout='8s'; "
                           "REFRESH MATERIALIZED VIEW CONCURRENTLY ice_totals; "
                           "SELECT sum(total) FROM ice_totals;\n")
        writer.stdin.flush()
        assert writer.stdout.readline().strip() == str(before + 77)
        assert run("SELECT sum(total) FROM ice_totals") == str(before)
        run("""DO $$ BEGIN
                REFRESH MATERIALIZED VIEW CONCURRENTLY ice_totals;
                RAISE EXCEPTION 'overlapping publication succeeded';
            EXCEPTION WHEN serialization_failure THEN NULL;
            END $$;""")
        writer.stdin.write("COMMIT;\n")
        writer.stdin.close()
        assert writer.wait(timeout=15) == 0
    finally:
        if writer.poll() is None:
            writer.kill()
assert run("SELECT sum(total) FROM ice_totals") == str(before + 77)
print("Concurrent Iceberg publication checks passed")

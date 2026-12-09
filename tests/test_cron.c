/* Scheduler contract: a job's schedule must decide when it fires.
   Regression for the defect the acceptance run found — cron_tick fired a job
   scheduled `0 3 1 1 *` the moment it was created, because next_run_at was
   CURRENT_TIMESTAMP and any job with last_run_at NULL counted as due. */
#include "belya_agent.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static void set_next(BelyaAgent *a, const char *name, const char *when) {
    char sql[256];
    snprintf(sql, sizeof(sql),
             "UPDATE cron_jobs SET next_run_at = datetime(CURRENT_TIMESTAMP, '%s') WHERE name = '%s';",
             when, name);
    assert(sqlite3_exec(a->db, sql, 0, 0, 0) == SQLITE_OK);
}

int main(void) {
    BelyaAgent *a = belya_agent_init(NULL, ":memory:", "cron test");
    assert(a && a->db);

    /* 1. A far-future job must not fire just because it never ran. */
    assert(belya_agent_cron_create(a, "far", "0 3 1 1 *", "never fire") > 0);
    DynString logs = dyn_str_new();
    int fired = belya_agent_cron_tick(a, &logs);
    printf("far-future tick fired=%d\n", fired);
    assert(fired == 0);

    /* 2. A job that is actually due fires exactly once. */
    assert(belya_agent_cron_create(a, "due", "* * * * *", "due now") > 0);
    set_next(a, "due", "-1 minute");
    fired = belya_agent_cron_tick(a, &logs);
    printf("due tick fired=%d\n", fired);
    assert(fired == 1);

    /* 3. It is rescheduled from its own spec, so the next tick is quiet. */
    fired = belya_agent_cron_tick(a, &logs);
    printf("immediate re-tick fired=%d\n", fired);
    assert(fired == 0);

    sqlite3_stmt *st = NULL;
    assert(sqlite3_prepare_v2(a->db,
        "SELECT (julianday(next_run_at) - julianday(CURRENT_TIMESTAMP)) * 86400 FROM cron_jobs WHERE name='due';",
        -1, &st, NULL) == SQLITE_OK);
    assert(sqlite3_step(st) == SQLITE_ROW);
    double delta = sqlite3_column_double(st, 0);
    sqlite3_finalize(st);
    printf("due next_run in %.0fs\n", delta);
    assert(delta > 0.0 && delta <= 120.0);

    /* 4. Interval specs are schedulable too. */
    assert(belya_agent_cron_create(a, "iv", "5m", "interval") > 0);
    st = NULL;
    assert(sqlite3_prepare_v2(a->db,
        "SELECT (julianday(next_run_at) - julianday(CURRENT_TIMESTAMP)) * 86400 FROM cron_jobs WHERE name='iv';",
        -1, &st, NULL) == SQLITE_OK);
    assert(sqlite3_step(st) == SQLITE_ROW);
    delta = sqlite3_column_double(st, 0);
    sqlite3_finalize(st);
    printf("interval next_run in %.0fs\n", delta);
    assert(delta > 240.0 && delta <= 360.0);

    dyn_str_free(&logs);
    belya_agent_free(a);
    printf("cron scheduler tests: PASSED\n");
    return 0;
}

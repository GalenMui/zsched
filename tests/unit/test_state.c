/*
 * zsched — command state machine tests.
 * SPDX-License-Identifier: Apache-2.0
 *
 * These enforce the invariants in docs/verification/VERIFICATION_PLAN.md that
 * do not need hardware: terminal states are absorbing, every accepted command
 * has a path to a terminal state, and no illegal transition is permitted.
 */

#include "../zstest.h"
#include "zsched/zsched.h"

ZST_CASE(terminal_states_are_absorbing)
{
    /* Invariant V-2: no completed job returns to a runnable state. */
    const zs_cmd_state_t terminal[] = { ZS_CMD_COMPLETED, ZS_CMD_CANCELLED,
                                        ZS_CMD_FAILED, ZS_CMD_TIMEDOUT };
    size_t i;
    int to;

    for (i = 0; i < sizeof(terminal) / sizeof(terminal[0]); i++) {
        ZST_CHECK(zs_cmd_state_is_terminal(terminal[i]));
        for (to = 0; to < ZS_CMD_STATE_MAX; to++) {
            ZST_CHECK(!zs_cmd_transition_valid(terminal[i],
                                               (zs_cmd_state_t)to));
        }
    }
}

ZST_CASE(non_terminal_states_are_not_terminal)
{
    const zs_cmd_state_t live[] = { ZS_CMD_NEW, ZS_CMD_PENDING, ZS_CMD_INFLIGHT,
                                    ZS_CMD_RUNNING, ZS_CMD_SUSPENDING,
                                    ZS_CMD_SUSPENDED };
    size_t i;
    for (i = 0; i < sizeof(live) / sizeof(live[0]); i++) {
        ZST_CHECK(!zs_cmd_state_is_terminal(live[i]));
    }
}

ZST_CASE(happy_path_is_legal)
{
    ZST_CHECK(zs_cmd_transition_valid(ZS_CMD_NEW, ZS_CMD_PENDING));
    ZST_CHECK(zs_cmd_transition_valid(ZS_CMD_PENDING, ZS_CMD_INFLIGHT));
    ZST_CHECK(zs_cmd_transition_valid(ZS_CMD_INFLIGHT, ZS_CMD_RUNNING));
    ZST_CHECK(zs_cmd_transition_valid(ZS_CMD_RUNNING, ZS_CMD_COMPLETED));
}

ZST_CASE(preemption_cycle_is_legal)
{
    /* The Lv3b round trip: running -> suspending -> suspended -> pending. */
    ZST_CHECK(zs_cmd_transition_valid(ZS_CMD_RUNNING, ZS_CMD_SUSPENDING));
    ZST_CHECK(zs_cmd_transition_valid(ZS_CMD_SUSPENDING, ZS_CMD_SUSPENDED));
    ZST_CHECK(zs_cmd_transition_valid(ZS_CMD_SUSPENDED, ZS_CMD_PENDING));
    ZST_CHECK(zs_cmd_transition_valid(ZS_CMD_PENDING, ZS_CMD_INFLIGHT));
}

ZST_CASE(illegal_transitions_are_rejected)
{
    /* Cannot skip the queue: pending work must be launched before it runs. */
    ZST_CHECK(!zs_cmd_transition_valid(ZS_CMD_PENDING, ZS_CMD_RUNNING));
    /* Cannot un-launch into NEW. */
    ZST_CHECK(!zs_cmd_transition_valid(ZS_CMD_INFLIGHT, ZS_CMD_NEW));
    /* Cannot suspend something that was never launched. */
    ZST_CHECK(!zs_cmd_transition_valid(ZS_CMD_PENDING, ZS_CMD_SUSPENDED));
    /* Cannot complete straight from NEW. */
    ZST_CHECK(!zs_cmd_transition_valid(ZS_CMD_NEW, ZS_CMD_COMPLETED));
}

ZST_CASE(every_live_state_can_reach_a_terminal)
{
    /* Invariant V-3: nothing can get stuck. Breadth-first reachability. */
    int reaches[ZS_CMD_STATE_MAX];
    int from;
    int changed = 1;
    int i;

    for (i = 0; i < ZS_CMD_STATE_MAX; i++) {
        reaches[i] = zs_cmd_state_is_terminal((zs_cmd_state_t)i);
    }
    while (changed) {
        changed = 0;
        for (from = 0; from < ZS_CMD_STATE_MAX; from++) {
            int to;
            if (reaches[from]) continue;
            for (to = 0; to < ZS_CMD_STATE_MAX; to++) {
                if (zs_cmd_transition_valid((zs_cmd_state_t)from,
                                            (zs_cmd_state_t)to) &&
                    reaches[to]) {
                    reaches[from] = 1;
                    changed = 1;
                    break;
                }
            }
        }
    }
    for (i = 0; i < ZS_CMD_STATE_MAX; i++) {
        ZST_CHECK(reaches[i]);
    }
}

ZST_CASE(out_of_range_states_are_rejected)
{
    ZST_CHECK(!zs_cmd_transition_valid((zs_cmd_state_t)-1, ZS_CMD_PENDING));
    ZST_CHECK(!zs_cmd_transition_valid(ZS_CMD_NEW,
                                       (zs_cmd_state_t)ZS_CMD_STATE_MAX));
    ZST_CHECK(!zs_cmd_transition_valid((zs_cmd_state_t)999,
                                       (zs_cmd_state_t)999));
}

ZST_CASE(enum_strings_are_total)
{
    int i;
    for (i = 0; i < ZS_CMD_STATE_MAX; i++) {
        ZST_CHECK_EQ_I(strcmp(zs_cmd_state_string((zs_cmd_state_t)i),
                              "unknown") != 0, 1);
    }
    ZST_CHECK_EQ_STR(zs_status_string(ZS_OK), "ok");
    ZST_CHECK_EQ_STR(zs_preempt_level_string(ZS_PREEMPT_RESTORE),
                     "restore(Lv3b)");
    ZST_CHECK_EQ_STR(zs_queue_state_string(ZS_QUEUE_READY), "ready");
    ZST_CHECK_EQ_STR(zs_version_string(), "0.1.0");
}

ZST_CASE(config_defaults_are_sane)
{
    zs_runtime_config_t rc;
    zs_queue_config_t qc;
    zs_job_desc_t job;
    zs_hints_t h;

    zs_runtime_config_init(&rc);
    ZST_CHECK_EQ_STR(rc.policy, "fifo");
    ZST_CHECK_EQ_I(rc.scheduler_enabled, 1);
    ZST_CHECK(rc.tick_ns > 0);

    zs_queue_config_init(&qc);
    ZST_CHECK_EQ_I(qc.capacity, 256);
    ZST_CHECK_EQ_I(qc.launch_threshold, 4);
    ZST_CHECK_EQ_I(qc.level, ZS_PREEMPT_RESTORE);

    zs_job_desc_init(&job);
    ZST_CHECK_EQ_I(job.hints.weight, 0);

    zs_hints_init(&h);
    ZST_CHECK_EQ_I(h.priority, ZS_PRIORITY_NORMAL);
    ZST_CHECK_EQ_I(h.preemptible, 1);
    /* 0 means "unspecified, derive from priority" — not "weight one". */
    ZST_CHECK_EQ_I(h.weight, 0);

    /* NULL must be tolerated, not crash. */
    zs_hints_init(NULL);
    zs_job_desc_init(NULL);
}

int main(void)
{
    ZST_SUITE_BEGIN("command state machine");
    ZST_RUN(terminal_states_are_absorbing);
    ZST_RUN(non_terminal_states_are_not_terminal);
    ZST_RUN(happy_path_is_legal);
    ZST_RUN(preemption_cycle_is_legal);
    ZST_RUN(illegal_transitions_are_rejected);
    ZST_RUN(every_live_state_can_reach_a_terminal);
    ZST_RUN(out_of_range_states_are_rejected);
    ZST_RUN(enum_strings_are_total);
    ZST_RUN(config_defaults_are_sane);
    ZST_SUITE_END();
}

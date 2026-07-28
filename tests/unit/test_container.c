/*
 * zsched — internal container and helper tests.
 * SPDX-License-Identifier: Apache-2.0
 *
 * The command pool is a bounded allocator: it is what turns queue capacity
 * into real backpressure instead of unbounded memory growth. Its accounting
 * has to be exact, so it gets direct tests rather than only being exercised
 * through the runtime.
 */

#include "../../runtime/internal.h"
#include "../zstest.h"

ZST_CASE(list_fifo_order)
{
    zs_cmd_list_t l;
    zs_command_t a, b, c;
    memset(&a, 0, sizeof(a));
    memset(&b, 0, sizeof(b));
    memset(&c, 0, sizeof(c));
    a.hw.id = 1; b.hw.id = 2; c.hw.id = 3;

    zs_cmd_list_init(&l);
    ZST_CHECK_EQ_I(l.count, 0);
    ZST_CHECK(zs_cmd_list_pop(&l) == NULL);

    zs_cmd_list_push(&l, &a);
    zs_cmd_list_push(&l, &b);
    zs_cmd_list_push(&l, &c);
    ZST_CHECK_EQ_I(l.count, 3);

    ZST_CHECK_EQ_I(zs_cmd_list_pop(&l)->hw.id, 1);
    ZST_CHECK_EQ_I(zs_cmd_list_pop(&l)->hw.id, 2);
    ZST_CHECK_EQ_I(zs_cmd_list_pop(&l)->hw.id, 3);
    ZST_CHECK_EQ_I(l.count, 0);
    ZST_CHECK(l.head == NULL && l.tail == NULL);
}

ZST_CASE(list_push_front_is_lifo)
{
    zs_cmd_list_t l;
    zs_command_t a, b;
    memset(&a, 0, sizeof(a));
    memset(&b, 0, sizeof(b));
    a.hw.id = 1; b.hw.id = 2;

    zs_cmd_list_init(&l);
    zs_cmd_list_push(&l, &a);
    /* A resumed command goes back to the front so it keeps its place. */
    zs_cmd_list_push_front(&l, &b);
    ZST_CHECK_EQ_I(zs_cmd_list_pop(&l)->hw.id, 2);
    ZST_CHECK_EQ_I(zs_cmd_list_pop(&l)->hw.id, 1);
}

ZST_CASE(list_remove_maintains_tail)
{
    zs_cmd_list_t l;
    zs_command_t a, b, c;
    memset(&a, 0, sizeof(a));
    memset(&b, 0, sizeof(b));
    memset(&c, 0, sizeof(c));
    a.hw.id = 1; b.hw.id = 2; c.hw.id = 3;

    zs_cmd_list_init(&l);
    zs_cmd_list_push(&l, &a);
    zs_cmd_list_push(&l, &b);
    zs_cmd_list_push(&l, &c);

    /* Removing the middle. */
    ZST_CHECK(zs_cmd_list_remove(&l, &b));
    ZST_CHECK_EQ_I(l.count, 2);
    /* Removing the tail must move the tail pointer back, or a later push
     * would corrupt the list. */
    ZST_CHECK(zs_cmd_list_remove(&l, &c));
    ZST_CHECK_EQ_I(l.count, 1);
    ZST_CHECK(l.tail == &a);
    zs_cmd_list_push(&l, &b);
    ZST_CHECK_EQ_I(zs_cmd_list_pop(&l)->hw.id, 1);
    ZST_CHECK_EQ_I(zs_cmd_list_pop(&l)->hw.id, 2);

    /* Removing something absent is a no-op, not a crash. */
    ZST_CHECK(!zs_cmd_list_remove(&l, &c));
}

ZST_CASE(pool_is_bounded_and_balanced)
{
    zs_cmd_pool_t p;
    zs_command_t *held[8];
    int i;

    ZST_CHECK_OK(zs_cmd_pool_init(&p, 8));
    for (i = 0; i < 8; i++) {
        held[i] = zs_cmd_pool_get(&p);
        ZST_CHECK(held[i] != NULL);
    }
    /* Exhausted: this is the backpressure that makes zs_submit return BUSY. */
    ZST_CHECK(zs_cmd_pool_get(&p) == NULL);
    ZST_CHECK_EQ_I(p.in_use, 8);

    for (i = 0; i < 8; i++) {
        zs_cmd_pool_put(&p, held[i]);
    }
    ZST_CHECK_EQ_I(p.in_use, 0);
    ZST_CHECK(zs_cmd_pool_get(&p) != NULL);

    zs_cmd_pool_fini(&p);
}

ZST_CASE(pool_frees_context_on_recycle)
{
    zs_cmd_pool_t p;
    zs_command_t *c;

    /* Contexts are runtime-owned; recycling must free them or a preempted
     * workload leaks one blob per preemption. ASan proves this test. */
    ZST_CHECK_OK(zs_cmd_pool_init(&p, 2));
    c = zs_cmd_pool_get(&p);
    ZST_CHECK(c != NULL);
    if (c != NULL) {
        c->hw.context = malloc(128);
        c->hw.context_bytes = 128;
        zs_cmd_pool_put(&p, c);
        ZST_CHECK(c->hw.context == NULL);
        ZST_CHECK_EQ_I(c->hw.context_bytes, 0);
    }
    zs_cmd_pool_fini(&p);
}

ZST_CASE(pool_rejects_zero_capacity)
{
    zs_cmd_pool_t p;
    memset(&p, 0, sizeof(p));
    ZST_CHECK_EQ_I(zs_cmd_pool_init(&p, 0), ZS_ERR_INVALID_ARG);
}

ZST_CASE(overflow_helpers_detect_wrap)
{
    uint64_t u;
    size_t s;

    ZST_CHECK(!zs_add_ovf_u64(1, 2, &u));
    ZST_CHECK_EQ_I(u, 3);
    ZST_CHECK(zs_add_ovf_u64(UINT64_MAX, 1, &u));

    ZST_CHECK(!zs_mul_ovf_size(4, 8, &s));
    ZST_CHECK_EQ_I(s, 32);
    ZST_CHECK(zs_mul_ovf_size((size_t)-1, 2, &s));
    /* Zero is not an overflow even though the check divides by a. */
    ZST_CHECK(!zs_mul_ovf_size(0, 999, &s));
    ZST_CHECK_EQ_I(s, 0);
}

ZST_CASE(time_is_monotonic_and_saturating)
{
    uint64_t a = zs_now_ns();
    uint64_t b = zs_now_ns();
    ZST_CHECK(b >= a);
    /* An infinite timeout must not wrap into the past. */
    ZST_CHECK(zs_deadline_ns(UINT64_MAX) == UINT64_MAX);
    ZST_CHECK(zs_deadline_ns(1000000) > zs_now_ns());
}

ZST_CASE(state_setter_refuses_illegal_moves)
{
    zs_command_t c;
    memset(&c, 0, sizeof(c));
    c.state = ZS_CMD_NEW;

    ZST_CHECK_OK(zs_command_set_state(&c, ZS_CMD_PENDING));
    ZST_CHECK_EQ_I(c.state, ZS_CMD_PENDING);
    /* Illegal: pending cannot jump straight to running. */
    ZST_CHECK_EQ_I(zs_command_set_state(&c, ZS_CMD_RUNNING), ZS_ERR_STATE);
    ZST_CHECK_EQ_I(c.state, ZS_CMD_PENDING); /* unchanged */
}

int main(void)
{
    zs_log_set(ZS_LOG_NONE, NULL, NULL); /* the illegal-move test logs an error */
    ZST_SUITE_BEGIN("internal containers");
    ZST_RUN(list_fifo_order);
    ZST_RUN(list_push_front_is_lifo);
    ZST_RUN(list_remove_maintains_tail);
    ZST_RUN(pool_is_bounded_and_balanced);
    ZST_RUN(pool_frees_context_on_recycle);
    ZST_RUN(pool_rejects_zero_capacity);
    ZST_RUN(overflow_helpers_detect_wrap);
    ZST_RUN(time_is_monotonic_and_saturating);
    ZST_RUN(state_setter_refuses_illegal_moves);
    ZST_SUITE_END();
}

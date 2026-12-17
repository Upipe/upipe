/*
 * Copyright (C) 2012-2014 OpenHeadend S.A.R.L.
 *
 * Authors: Christophe Massiot
 *
 * SPDX-License-Identifier: MIT
 */

/** @file
 * @short unit tests for TS split module
 */

#undef NDEBUG

#include "upipe/uprobe.h"
#include "upipe/uprobe_stdio.h"
#include "upipe/uprobe_prefix.h"
#include "upipe/umem.h"
#include "upipe/umem_alloc.h"
#include "upipe/udict.h"
#include "upipe/udict_inline.h"
#include "upipe/ubuf.h"
#include "upipe/ubuf_block_mem.h"
#include "upipe/uref.h"
#include "upipe/uref_block_flow.h"
#include "upipe/uref_block.h"
#include "upipe/uref_std.h"
#include "upipe/upipe.h"
#include "upipe-ts/uref_ts_flow.h"
#include "upipe-ts/upipe_ts_split.h"

#include <stdbool.h>
#include <stdlib.h>
#include <stdio.h>
#include <assert.h>

#include <bitstream/mpeg/ts.h>

#define UDICT_POOL_DEPTH 0
#define UREF_POOL_DEPTH 0
#define UBUF_POOL_DEPTH 0
#define UPROBE_LOG_LEVEL UPROBE_LOG_DEBUG

/** definition of our uprobe */
static int catch(struct uprobe *uprobe, struct upipe *upipe,
                 int event, va_list args)
{
    switch (event) {
        default:
            assert(0);
            break;
        case UPROBE_READY:
        case UPROBE_DEAD:
        case UPROBE_NEW_FLOW_DEF:
            break;
        case UPROBE_TS_SPLIT_ADD_PID: {
            unsigned int signature = va_arg(args, unsigned int);
            unsigned int pid = va_arg(args, unsigned int);
            assert(signature == UPIPE_TS_SPLIT_SIGNATURE);
            assert(pid == 68 || pid == 69 || pid == 70);
            break;
        }
        case UPROBE_TS_SPLIT_DEL_PID: {
            unsigned int signature = va_arg(args, unsigned int);
            unsigned int pid = va_arg(args, unsigned int);
            assert(signature == UPIPE_TS_SPLIT_SIGNATURE);
            assert(pid == 68 || pid == 69 || pid == 70);
            break;
        }
    }
    return UBASE_ERR_NONE;
}

struct test {
    uint16_t pid;
    bool got_packet;
    struct upipe upipe;
};

static struct upipe_mgr test_mgr;
static struct uprobe *uprobe_stdio;
static struct uref_mgr *uref_mgr;
static struct upipe *upipe_ts_split;
static struct upipe *upipe_sink68x[2] = { NULL, NULL };
static struct upipe *upipe_ts_split_output68x[2] = { NULL, NULL };

/** adds two PID 68 subs from inside the output of a PID 68 packet */
static void test_add_subs68(void)
{
    struct uref *flow_def = uref_block_flow_alloc_def(uref_mgr, "mpegts.");
    assert(flow_def != NULL);
    ubase_assert(uref_ts_flow_set_pid(flow_def, 68));
    for (int i = 0; i < 2; i++) {
        upipe_sink68x[i] = upipe_flow_alloc(&test_mgr,
                uprobe_use(uprobe_stdio), flow_def);
        assert(upipe_sink68x[i] != NULL);
        upipe_ts_split_output68x[i] = upipe_flow_alloc_sub(upipe_ts_split,
                uprobe_pfx_alloc_va(uprobe_use(uprobe_stdio), UPROBE_LOG_LEVEL,
                                    "ts split output 68.%d", i), flow_def);
        assert(upipe_ts_split_output68x[i] != NULL);
        ubase_assert(upipe_set_output(upipe_ts_split_output68x[i],
                                      upipe_sink68x[i]));
    }
    uref_free(flow_def);
}

/** helper phony pipe */
static struct upipe *test_alloc(struct upipe_mgr *mgr, struct uprobe *uprobe,
                                uint32_t signature, va_list args)
{
    struct uref *flow_def = va_arg(args, struct uref *);
    uint64_t pid;
    ubase_assert(uref_ts_flow_get_pid(flow_def, &pid));
    struct test *test = malloc(sizeof(struct test));
    assert(test != NULL);
    upipe_init(&test->upipe, mgr, uprobe);
    test->got_packet = false;
    test->pid = pid;
    return &test->upipe;
}

/** helper phony pipe */
static void test_input(struct upipe *upipe, struct uref *uref,
                       struct upump **upump_p)
{
    struct test *test = container_of(upipe, struct test, upipe);
    assert(uref != NULL);
    test->got_packet = true;
    const uint8_t *buffer;
    int size = -1;
    ubase_assert(uref_block_read(uref, 0, &size, &buffer));
    assert(size == TS_SIZE); //because of the way we allocated it
    assert(ts_validate(buffer));
    assert(ts_get_pid(buffer) == test->pid);
    uref_block_unmap(uref, 0);
    uref_free(uref);
    if (test->pid == 68 && upipe_sink68x[0] == NULL)
        test_add_subs68();
}

/** helper phony pipe */
static int test_control(struct upipe *upipe, int command, va_list args)
{
    switch (command) {
        case UPIPE_SET_FLOW_DEF:
            return UBASE_ERR_NONE;
        default:
            assert(0);
            return UBASE_ERR_UNHANDLED;
    }
}

/** helper phony pipe */
static void test_free(struct upipe *upipe)
{
    struct test *test = container_of(upipe, struct test, upipe);
    assert(test->got_packet);
    upipe_clean(upipe);
    free(test);
}

/** helper phony pipe */
static struct upipe_mgr test_mgr = {
    .refcount = NULL,
    .upipe_alloc = test_alloc,
    .upipe_input = test_input,
    .upipe_control = test_control
};

/* PID 70: subs whose output releases split subs (its own, the next one,
 * others) while it handles a packet */
#define NDEL 4
static struct ubuf_mgr *ubuf_mgr;
static struct upipe *del_subs[NDEL];
static struct upipe del_sinks[NDEL];
static unsigned del_mask[NDEL]; /* subs released by sink i on input */
static bool del_got[NDEL];
static int del_last = -1;       /* last sink to get a packet */
static int del_orig = -1;       /* sink that got the original uref */
static struct uref *del_uref;

static void del_input(struct upipe *upipe, struct uref *uref,
                      struct upump **upump_p)
{
    int i = upipe - del_sinks;
    assert(i >= 0 && i < NDEL);
    assert(!del_got[i]);
    del_got[i] = true;
    del_last = i;
    if (uref == del_uref)
        del_orig = i;
    uref_free(uref);
    for (int k = 0; k < NDEL; k++)
        if (del_mask[i] & (1u << k)) {
            assert(del_subs[k] != NULL);
            upipe_release(del_subs[k]);
            del_subs[k] = NULL;
        }
}

static int del_control(struct upipe *upipe, int command, va_list args)
{
    return command == UPIPE_SET_FLOW_DEF ? UBASE_ERR_NONE :
                                           UBASE_ERR_UNHANDLED;
}

static struct upipe_mgr del_mgr = {
    .refcount = NULL,
    .upipe_input = del_input,
    .upipe_control = del_control
};

/** sends a PID 70 packet to NDEL subs, sink i releasing the subs in
 * masks[i], and checks that the subs still alive when the walk reaches
 * them got it, and that the original uref went to the sub that was last
 * when the walk reached it (none if a sub after it was still there then) */
static void test_del(const unsigned masks[NDEL], unsigned expected,
                     int expected_orig)
{
    struct uref *flow_def = uref_block_flow_alloc_def(uref_mgr, "mpegts.");
    assert(flow_def != NULL);
    ubase_assert(uref_ts_flow_set_pid(flow_def, 70));
    for (int i = 0; i < NDEL; i++) {
        upipe_init(&del_sinks[i], &del_mgr, NULL);
        del_subs[i] = upipe_flow_alloc_sub(upipe_ts_split,
                uprobe_pfx_alloc_va(uprobe_use(uprobe_stdio), UPROBE_LOG_LEVEL,
                                    "ts split output 70.%d", i), flow_def);
        assert(del_subs[i] != NULL);
        ubase_assert(upipe_set_output(del_subs[i], &del_sinks[i]));
        del_mask[i] = masks[i];
        del_got[i] = false;
    }
    uref_free(flow_def);
    del_last = del_orig = -1;

    uint8_t *buffer;
    int size = -1;
    del_uref = uref_block_alloc(uref_mgr, ubuf_mgr, TS_SIZE);
    assert(del_uref != NULL);
    ubase_assert(uref_block_write(del_uref, 0, &size, &buffer));
    assert(size == TS_SIZE);
    ts_pad(buffer);
    ts_set_pid(buffer, 70);
    uref_block_unmap(del_uref, 0);
    upipe_input(upipe_ts_split, del_uref, NULL);

    unsigned got = 0;
    for (int i = 0; i < NDEL; i++)
        if (del_got[i])
            got |= 1u << i;
    assert(got == expected);
    assert(del_orig == expected_orig);
    assert(del_orig == -1 || del_orig == del_last);

    for (int i = 0; i < NDEL; i++) {
        if (del_subs[i] != NULL)
            upipe_release(del_subs[i]);
        del_subs[i] = NULL;
        upipe_clean(&del_sinks[i]);
    }
}

static void test_dels(void)
{
    /* sink 0 releases its own sub */
    test_del((const unsigned[NDEL]){ 1, 0, 0, 0 }, 0xf, 3);
    /* sink 0 releases the next sub */
    test_del((const unsigned[NDEL]){ 2, 0, 0, 0 }, 0xd, 3);
    /* sink 0 releases a later sub */
    test_del((const unsigned[NDEL]){ 4, 0, 0, 0 }, 0xb, 3);
    /* sink 0 releases the last sub, sink 2 becomes the last */
    test_del((const unsigned[NDEL]){ 8, 0, 0, 0 }, 0x7, 2);
    /* sink 1 releases an earlier sub */
    test_del((const unsigned[NDEL]){ 0, 1, 0, 0 }, 0xf, 3);
    /* the last sink releases its own sub */
    test_del((const unsigned[NDEL]){ 0, 0, 0, 8 }, 0xf, 3);
    /* sink 1 releases itself and every sub after it: it got a copy, as
     * the subs after it were there when it was reached */
    test_del((const unsigned[NDEL]){ 0, 0xe, 0, 0 }, 0x3, -1);
    /* sink 0 releases every sub */
    test_del((const unsigned[NDEL]){ 0xf, 0, 0, 0 }, 0x1, -1);
    /* every sink releases its own sub */
    test_del((const unsigned[NDEL]){ 1, 2, 4, 8 }, 0xf, 3);
    /* every sink releases the next sub */
    test_del((const unsigned[NDEL]){ 2, 0, 8, 0 }, 0x5, -1);
}

int main(int argc, char *argv[])
{
    struct umem_mgr *umem_mgr = umem_alloc_mgr_alloc();
    assert(umem_mgr != NULL);
    struct udict_mgr *udict_mgr = udict_inline_mgr_alloc(UDICT_POOL_DEPTH,
                                                         umem_mgr, -1, -1);
    assert(udict_mgr != NULL);
    uref_mgr = uref_std_mgr_alloc(UREF_POOL_DEPTH, udict_mgr, 0);
    assert(uref_mgr != NULL);
    ubuf_mgr = ubuf_block_mem_mgr_alloc(UBUF_POOL_DEPTH,
                                                         UBUF_POOL_DEPTH,
                                                         umem_mgr, 0, 0, -1, 0);
    assert(ubuf_mgr != NULL);
    struct uprobe uprobe;
    uprobe_init(&uprobe, catch, NULL);
    uprobe_stdio = uprobe_stdio_alloc(&uprobe, stdout, UPROBE_LOG_LEVEL);
    assert(uprobe_stdio != NULL);

    struct uref *uref;
    uref = uref_block_flow_alloc_def(uref_mgr, "mpegts.");
    assert(uref != NULL);

    struct upipe_mgr *upipe_ts_split_mgr = upipe_ts_split_mgr_alloc();
    assert(upipe_ts_split_mgr != NULL);
    upipe_ts_split = upipe_void_alloc(upipe_ts_split_mgr,
            uprobe_pfx_alloc(uprobe_use(uprobe_stdio), UPROBE_LOG_LEVEL,
                             "ts split"));
    assert(upipe_ts_split != NULL);
    ubase_assert(upipe_set_flow_def(upipe_ts_split, uref));

    ubase_assert(uref_ts_flow_set_pid(uref, 68));
    struct upipe *upipe_sink68 = upipe_flow_alloc(&test_mgr,
            uprobe_use(uprobe_stdio), uref);
    assert(upipe_sink68 != NULL);

    struct upipe *upipe_ts_split_output68 = upipe_flow_alloc_sub(upipe_ts_split,
            uprobe_pfx_alloc(uprobe_use(uprobe_stdio), UPROBE_LOG_LEVEL,
                             "ts split output 68"), uref);
    assert(upipe_ts_split_output68 != NULL);
    ubase_assert(upipe_set_output(upipe_ts_split_output68, upipe_sink68));

    ubase_assert(uref_ts_flow_set_pid(uref, 69));
    struct upipe *upipe_sink69 = upipe_flow_alloc(&test_mgr,
            uprobe_use(uprobe_stdio), uref);
    assert(upipe_sink69 != NULL);

    struct upipe *upipe_ts_split_output69 = upipe_flow_alloc_sub(upipe_ts_split,
            uprobe_pfx_alloc(uprobe_use(uprobe_stdio), UPROBE_LOG_LEVEL,
                             "ts split output 69"), uref);
    assert(upipe_ts_split_output69 != NULL);
    ubase_assert(upipe_set_output(upipe_ts_split_output69, upipe_sink69));
    uref_free(uref);

    uint8_t *buffer;
    int size;
    uref = uref_block_alloc(uref_mgr, ubuf_mgr, TS_SIZE);
    assert(uref != NULL);
    size = -1;
    ubase_assert(uref_block_write(uref, 0, &size, &buffer));
    assert(size == TS_SIZE);
    ts_pad(buffer);
    ts_set_pid(buffer, 68);
    uref_block_unmap(uref, 0);
    upipe_input(upipe_ts_split, uref, NULL);
    assert(upipe_sink68x[0] != NULL);

    /* all PID 68 subs get the next packet */
    uref = uref_block_alloc(uref_mgr, ubuf_mgr, TS_SIZE);
    assert(uref != NULL);
    size = -1;
    ubase_assert(uref_block_write(uref, 0, &size, &buffer));
    assert(size == TS_SIZE);
    ts_pad(buffer);
    ts_set_pid(buffer, 68);
    uref_block_unmap(uref, 0);
    upipe_input(upipe_ts_split, uref, NULL);

    uref = uref_block_alloc(uref_mgr, ubuf_mgr, TS_SIZE);
    assert(uref != NULL);
    size = -1;
    ubase_assert(uref_block_write(uref, 0, &size, &buffer));
    assert(size == TS_SIZE);
    ts_pad(buffer);
    ts_set_pid(buffer, 69);
    uref_block_unmap(uref, 0);
    upipe_input(upipe_ts_split, uref, NULL);

    test_dels();

    upipe_release(upipe_ts_split_output68);
    upipe_release(upipe_ts_split_output68x[0]);
    upipe_release(upipe_ts_split_output68x[1]);
    upipe_release(upipe_ts_split_output69);
    upipe_release(upipe_ts_split);
    upipe_mgr_release(upipe_ts_split_mgr); // nop

    test_free(upipe_sink68);
    test_free(upipe_sink68x[0]);
    test_free(upipe_sink68x[1]);
    test_free(upipe_sink69);

    uref_mgr_release(uref_mgr);
    ubuf_mgr_release(ubuf_mgr);
    udict_mgr_release(udict_mgr);
    umem_mgr_release(umem_mgr);
    uprobe_release(uprobe_stdio);

    return 0;
}

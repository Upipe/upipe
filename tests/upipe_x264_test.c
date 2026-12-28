/*
 * Copyright (C) 2012-2014 OpenHeadend S.A.R.L.
 *
 * Authors: Christophe Massiot
 *
 * SPDX-License-Identifier: MIT
 */

/** @file
 * @short unit tests for upipe x264 module
 */

#undef NDEBUG

#include "upipe/uclock.h"
#include "upipe/uprobe.h"
#include "upipe/uprobe_prefix.h"
#include "upipe/uprobe_stdio.h"
#include "upipe/uprobe_ubuf_mem.h"
#include "upipe/umem.h"
#include "upipe/umem_alloc.h"
#include "upipe/ubuf.h"
#include "upipe/ubuf_pic_mem.h"
#include "upipe/udict.h"
#include "upipe/udict_inline.h"
#include "upipe/udict_dump.h"
#include "upipe/uref.h"
#include "upipe/uref_std.h"
#include "upipe/uref_clock.h"
#include "upipe/uref_pic.h"
#include "upipe/uref_pic_flow.h"
#include "upipe/upipe.h"
#include "upipe/upipe_helper_upipe.h"

#include "upipe-x264/upipe_x264.h"

#include <stdio.h>
#include <stdlib.h>
#include <assert.h>

#define UDICT_POOL_DEPTH    0
#define UREF_POOL_DEPTH     0
#define UBUF_POOL_DEPTH     0
#define UBUF_PREPEND        0
#define UBUF_APPEND         0
#define UBUF_ALIGN          16
#define UBUF_ALIGN_OFFSET   0

UREF_ATTR_UNSIGNED(x264_test, counter, "x264.test.id", frame id);

static int limit = 60;
static uint64_t width = 96;
static uint64_t height = 64;
static const char *threads = NULL;
static int uprobe_log_level = UPROBE_LOG_DEBUG;

/** phony pipe to test upipe_x264 */
struct x264_test {
    int counter;
    struct upipe upipe;
};

/** helper phony pipe to test upipe_x264 */
UPIPE_HELPER_UPIPE(x264_test, upipe, 0);

/** helper phony pipe */
static struct upipe *test_alloc(struct upipe_mgr *mgr, struct uprobe *uprobe,
                                uint32_t signature, va_list args)
{
    struct x264_test *x264_test = malloc(sizeof(struct x264_test));
    assert(x264_test != NULL);
    upipe_init(&x264_test->upipe, mgr, uprobe);
    x264_test->counter = 0;
    upipe_throw_ready(&x264_test->upipe);
    return &x264_test->upipe;
}

/** helper phony pipe */
static void test_input(struct upipe *upipe, struct uref *uref,
                       struct upump **upump_p)
{
    struct x264_test *x264_test = x264_test_from_upipe(upipe);
    uint64_t pts = 0, dts = 0, counter = 0;
    ubase_assert(uref_x264_test_get_counter(uref, &counter));
    if (uref->udict != NULL) {
        udict_dump(uref->udict, upipe->uprobe);
    }
    if (!ubase_check(uref_clock_get_pts_prog(uref, &pts))) {
        upipe_warn(upipe, "received packet with no pts");
    }
    if (!ubase_check(uref_clock_get_dts_prog(uref, &dts))) {
        upipe_warn(upipe, "received packet with no dts");
    }
    upipe_notice_va(upipe, "received pic %" PRIu64 ", pts: %" PRIu64 " , dts: %" PRIu64,
                    counter, pts, dts);
    x264_test->counter++;

    uref_free(uref);
}

/** helper phony pipe */
static int test_control(struct upipe *upipe, int command, va_list args)
{
    switch (command) {
        case UPIPE_SET_FLOW_DEF:
            return UBASE_ERR_NONE;
        case UPIPE_REGISTER_REQUEST: {
            struct urequest *urequest = va_arg(args, struct urequest *);
            return upipe_throw_provide_request(upipe, urequest);
        }
        case UPIPE_UNREGISTER_REQUEST:
            return UBASE_ERR_NONE;
        default:
            assert(0);
            return UBASE_ERR_UNHANDLED;
    }
}

/** helper phony pipe */
static void test_free(struct upipe *upipe)
{
    struct x264_test *x264_test = x264_test_from_upipe(upipe);
    upipe_throw_dead(upipe);
    upipe_clean(upipe);
    free(x264_test);
}

/** helper phony pipe */
static struct upipe_mgr x264_test_mgr = {
    .refcount = NULL,
    .signature = 0,
    .upipe_alloc = test_alloc,
    .upipe_input = test_input,
    .upipe_control = test_control
};


static void fill_pic(struct uref *uref, int counter)
{
    ubase_assert(uref_x264_test_set_counter(uref, counter));
    size_t hsize, vsize;
    uint8_t macropixel;
    assert(ubase_check(uref_pic_size(uref, &hsize, &vsize, &macropixel)));

    const char *chroma;
    uref_pic_foreach_plane(uref, chroma) {
        size_t stride;
        uint8_t hsub, vsub, macropixel_size;
        assert(ubase_check(uref_pic_plane_size(uref, chroma, &stride, &hsub, &vsub,
                                   &macropixel_size)));
        int hoctets = hsize * macropixel_size / hsub / macropixel;
        uint8_t *buffer;
        assert(ubase_check(uref_pic_plane_write(uref, chroma, 0, 0, -1, -1, &buffer)));

        for (int y = 0; y < vsize / vsub; y++) {
            for (int x = 0; x < hoctets; x++)
                buffer[x] = 1 + (y * hoctets) + x + counter * 5;
            buffer += stride;
        }
        assert(ubase_check(uref_pic_plane_unmap(uref, chroma, 0, 0, -1, -1)));
    }
}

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
    }
    return UBASE_ERR_NONE;
}

int main(int argc, char **argv)
{
    bool change_size = false;
    int expected = limit;
    int c;
    printf("Compiled %s %s (%s)\n", __DATE__, __TIME__, __FILE__);

    while ((c = getopt(argc, argv, "vqc:t:w:h:F")) != -1) {
        switch (c) {
            case 'v':
                uprobe_log_level--;
                if (uprobe_log_level < UPROBE_LOG_VERBOSE)
                    uprobe_log_level = UPROBE_LOG_VERBOSE;
                break;
            case 'q':
                uprobe_log_level++;
                if (uprobe_log_level > UPROBE_LOG_ERROR)
                    uprobe_log_level = UPROBE_LOG_ERROR;
                break;
            case 'c':
                limit = atoi(optarg);
                break;
            case 't':
                threads = optarg;
                break;
            case 'w':
                width = strtoull(optarg, NULL, 10);
                break;
            case 'h':
                height = strtoull(optarg, NULL, 10);
                break;
            case 'F':
                change_size = true;
                break;
            default:
                printf("Invalid options '%c'\n", c);
                exit(-1);
        }
    }

    struct uref *pic;
    int counter = 0;
    uint64_t pts;

    /* upipe env */
    struct umem_mgr *umem_mgr = umem_alloc_mgr_alloc();
    assert(umem_mgr != NULL);
    struct udict_mgr *udict_mgr = udict_inline_mgr_alloc(UDICT_POOL_DEPTH, umem_mgr, -1, -1);
    assert(udict_mgr != NULL);
    struct uref_mgr *uref_mgr = uref_std_mgr_alloc(UREF_POOL_DEPTH, udict_mgr, 0);
    assert(uref_mgr != NULL);
    /* planar YUV (I420) */
    struct ubuf_mgr *pic_mgr = ubuf_pic_mem_mgr_alloc(UBUF_POOL_DEPTH, UBUF_POOL_DEPTH, umem_mgr, 1,
                                      UBUF_PREPEND, UBUF_APPEND,
                                      UBUF_PREPEND, UBUF_APPEND,
                                      UBUF_ALIGN, UBUF_ALIGN_OFFSET);
    assert(pic_mgr != NULL);
    ubase_assert(ubuf_pic_mem_mgr_add_plane(pic_mgr, "y8", 1, 1, 1));
    ubase_assert(ubuf_pic_mem_mgr_add_plane(pic_mgr, "u8", 2, 2, 1));
    ubase_assert(ubuf_pic_mem_mgr_add_plane(pic_mgr, "v8", 2, 2, 1));

    struct uprobe uprobe;
    uprobe_init(&uprobe, catch, NULL);
    struct uprobe *logger =
        uprobe_stdio_alloc(&uprobe, stdout, uprobe_log_level);
    assert(logger != NULL);
    logger = uprobe_ubuf_mem_alloc(logger, umem_mgr, UBUF_POOL_DEPTH,
                                   UBUF_POOL_DEPTH);
    assert(logger != NULL);

    /* x264 manager */
    struct upipe_mgr *upipe_x264_mgr = upipe_x264_mgr_alloc();

    /* send flow definition */
    struct uref *flow_def = uref_pic_flow_alloc_def(uref_mgr, 1);
    assert(flow_def);
    ubase_assert(uref_pic_flow_add_plane(flow_def, 1, 1, 1, "y8"));
    ubase_assert(uref_pic_flow_add_plane(flow_def, 2, 2, 1, "u8"));
    ubase_assert(uref_pic_flow_add_plane(flow_def, 2, 2, 1, "v8"));
    ubase_assert(uref_pic_flow_set_hsize(flow_def, width));
    ubase_assert(uref_pic_flow_set_vsize(flow_def, height));
    struct urational fps = { .num = 25, .den = 1 };
    ubase_assert(uref_pic_flow_set_fps(flow_def, fps));

    /* x264 pipe */
    struct upipe *x264 = upipe_void_alloc(upipe_x264_mgr,
                    uprobe_pfx_alloc(uprobe_use(logger), UPROBE_LOG_VERBOSE,
                                     "x264"));
    assert(x264);
    ubase_assert(upipe_set_flow_def(x264, flow_def));

    /* x264_test */
    struct upipe *x264_test = upipe_void_alloc(&x264_test_mgr,
                    uprobe_pfx_alloc(uprobe_use(logger), UPROBE_LOG_VERBOSE,
                                     "x264_test"));
    ubase_assert(upipe_set_output(x264, x264_test));

    /* test controls */
    ubase_assert(upipe_x264_set_default_preset(x264, "placebo", "film"));
    ubase_assert(upipe_x264_set_profile(x264, "baseline"));
    ubase_assert(upipe_x264_set_default_preset(x264, "faster", NULL));
    ubase_assert(upipe_x264_set_profile(x264, "high"));
    ubase_assert(upipe_x264_set_default(x264));
    /* frame threads */
    if (threads)
        ubase_assert(upipe_set_option(x264, "threads", threads));

    /* encoding test */
    for (int i = 0; i < limit; i++) {
        uprobe_notice_va(logger, NULL, "Sending pic %d\n", ++counter);
        pic = uref_pic_alloc(uref_mgr, pic_mgr, width, height);
        assert(pic);
        fill_pic(pic, counter);
        pts = counter * fps.den * UCLOCK_FREQ / fps.num;
        uref_clock_set_pts_orig(pic, pts);
        uref_clock_set_pts_sys(pic, pts);
        uref_clock_set_pts_prog(pic, pts + UINT32_MAX);
        upipe_input(x264, pic, NULL);
    }

    uprobe_notice_va(logger, NULL, "Sending invalid pic %d\n", ++counter);
    pic = uref_pic_alloc(uref_mgr, pic_mgr, width / 2, height / 2);
    assert(pic);
    fill_pic(pic, counter);
    pts = counter * fps.den * UCLOCK_FREQ / fps.num;
    uref_clock_set_pts_orig(pic, pts);
    uref_clock_set_pts_sys(pic, pts);
    uref_clock_set_pts_prog(pic, pts + UINT32_MAX);
    upipe_input(x264, pic, NULL);

    if (change_size) {
        ubase_assert(uref_pic_flow_set_hsize(flow_def, width / 2));
        ubase_assert(uref_pic_flow_set_vsize(flow_def, height / 2));
        ubase_assert(upipe_set_flow_def(x264, flow_def));

        /* encoding test */
        for (int i = 0; i < limit; i++) {
            uprobe_notice_va(logger, NULL, "Sending pic %d\n", ++counter);
            pic = uref_pic_alloc(uref_mgr, pic_mgr, width / 2, height / 2);
            assert(pic);
            fill_pic(pic, counter);
            pts = counter * fps.den * UCLOCK_FREQ / fps.num;
            uref_clock_set_pts_orig(pic, pts);
            uref_clock_set_pts_sys(pic, pts);
            uref_clock_set_pts_prog(pic, pts + UINT32_MAX);
            upipe_input(x264, pic, NULL);
        }
        expected += limit;
    }

    uref_free(flow_def);

    /* release pipes */
    upipe_release(x264);

    /* every valid picture must have been encoded */
    struct x264_test *test = x264_test_from_upipe(x264_test);
    assert(test->counter == expected);
    test_free(x264_test);

    /* clean everything */
    upipe_mgr_release(upipe_x264_mgr); // noop
    ubuf_mgr_release(pic_mgr);
    uref_mgr_release(uref_mgr);
    uprobe_release(logger);
    uprobe_clean(&uprobe);
    udict_mgr_release(udict_mgr);
    umem_mgr_release(umem_mgr);

    return 0;
}

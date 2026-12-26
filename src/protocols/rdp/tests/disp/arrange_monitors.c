/*
 * Licensed to the Apache Software Foundation (ASF) under one
 * or more contributor license agreements.  See the NOTICE file
 * distributed with this work for additional information
 * regarding copyright ownership.  The ASF licenses this file
 * to you under the Apache License, Version 2.0 (the
 * "License"); you may not use this file except in compliance
 * with the License.  You may obtain a copy of the License at
 *
 *   http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing,
 * software distributed under the License is distributed on an
 * "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
 * KIND, either express or implied.  See the License for the
 * specific language governing permissions and limitations
 * under the License.
 */

#include "channels/disp.h"

#include <CUnit/CUnit.h>
#include <guacamole/mem.h>
#include <guacamole/rect.h>

#include <limits.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

/*
 * Tests for guac_rdp_disp_arrange_monitors(), which turns the positions of
 * browser windows into a monitor layout acceptable to an RDP server, and for
 * guac_rdp_disp_set_published_monitors(), which determines whether a change in
 * layout requires that the default layer be sent again.
 */

/**
 * Shorthand for a monitor having the given requested offsets and size.
 */
#define MONITOR(left, top, width, height) {     \
        .requested_left = (left),               \
        .requested_top = (top),                 \
        .requested_width = (width),             \
        .requested_height = (height)            \
    }

/**
 * Asserts that the given monitor was assigned the given offsets.
 */
#define ASSERT_PLACED_AT(monitor, left, top) do {       \
        CU_ASSERT_EQUAL((monitor).left_offset, left);   \
        CU_ASSERT_EQUAL((monitor).top_offset, top);     \
    } while (0)

/**
 * Asserts that the given layout can be used by an RDP server: the primary
 * monitor is at (0, 0), no monitors overlap, and all monitors are connected.
 */
static void assert_valid(const guac_rdp_disp_monitor* monitors, int count) {

    guac_rect rects[8];
    bool reached[8] = { true };

    ASSERT_PLACED_AT(monitors[0], 0, 0);

    for (int i = 0; i < count; i++) {
        guac_rect_init(&rects[i], monitors[i].left_offset, monitors[i].top_offset,
                monitors[i].requested_width, monitors[i].requested_height);
        for (int j = 0; j < i; j++)
            CU_ASSERT_FALSE(guac_rect_intersects(&rects[i], &rects[j]));
    }

    /* Follow shared edges (not only corners) from the primary monitor */
    for (int pass = 0; pass < count; pass++) {
        for (int i = 0; i < count; i++) {
            for (int j = 0; j < count; j++) {

                const guac_rect* a = &rects[i];
                const guac_rect* b = &rects[j];

                bool side = (a->right == b->left || b->right == a->left)
                    && a->top < b->bottom && b->top < a->bottom;
                bool stacked = (a->bottom == b->top || b->bottom == a->top)
                    && a->left < b->right && b->left < a->right;

                if (reached[i] && (side || stacked))
                    reached[j] = true;

            }
        }
    }

    for (int i = 0; i < count; i++)
        CU_ASSERT_TRUE(reached[i]);

}

/**
 * Verifies that monitors are placed in a row in order of position if the
 * client does not provide left offsets, as is the case for older clients, and
 * that a monitor too far below that row to touch it is placed below instead.
 */
void test_disp__arrange_monitors_no_left_offset(void) {

    guac_rdp_disp_monitor monitors[] = {
        MONITOR(0,       0,  1920, 1080),
        MONITOR(INT_MIN, 50, 1280, 720),
        MONITOR(INT_MIN, 0,  1600, 900)
    };

    guac_rdp_disp_arrange_monitors(monitors, 3);
    assert_valid(monitors, 3);
    ASSERT_PLACED_AT(monitors[1], 1920, 50);
    ASSERT_PLACED_AT(monitors[2], 3200, 0);

    /* The closest position touching the primary monitor is below it */
    guac_rdp_disp_monitor below[] = {
        MONITOR(0,       0,    1920, 1080),
        MONITOR(INT_MIN, 1500, 1280, 720)
    };

    guac_rdp_disp_arrange_monitors(below, 2);
    assert_valid(below, 2);
    ASSERT_PLACED_AT(below[1], 1919, 1080);

}

/**
 * Verifies that a monitor can be placed on each side of the primary monitor,
 * and that the space taken by window borders and toolbars is removed.
 */
void test_disp__arrange_monitors_each_side(void) {

    guac_rdp_disp_monitor monitors[] = {
        MONITOR(0,     0,     1904, 950),
        MONITOR(1920,  0,     1904, 1010),
        MONITOR(-1920, 0,     1904, 1010),
        MONITOR(0,     -1080, 1904, 1010),
        MONITOR(0,     1080,  1904, 1010)
    };

    guac_rdp_disp_arrange_monitors(monitors, 5);
    assert_valid(monitors, 5);
    ASSERT_PLACED_AT(monitors[1], 1904, 0);
    ASSERT_PLACED_AT(monitors[2], -1904, 0);
    ASSERT_PLACED_AT(monitors[3], 0, -1010);
    CU_ASSERT_TRUE(monitors[4].top_offset >= 950);

}

/**
 * Verifies that the order in which windows are opened does not affect where
 * they are placed.
 */
void test_disp__arrange_monitors_order(void) {

    guac_rdp_disp_monitor monitors[] = {
        MONITOR(0,     0, 1904, 950),
        MONITOR(-3840, 0, 1904, 950),
        MONITOR(-1920, 0, 1904, 950)
    };

    guac_rdp_disp_arrange_monitors(monitors, 3);
    assert_valid(monitors, 3);
    ASSERT_PLACED_AT(monitors[1], -3808, 0);
    ASSERT_PLACED_AT(monitors[2], -1904, 0);

}

/**
 * Verifies that a window in front of the primary monitor's window, such as
 * one that has just been opened, extends the desktop to the right.
 */
void test_disp__arrange_monitors_in_front(void) {

    guac_rdp_disp_monitor monitors[] = {
        MONITOR(0,    0,   1920, 1080),
        MONITOR(100,  100, 800,  600),
        MONITOR(1930, 0,   1920, 1080)
    };

    guac_rdp_disp_arrange_monitors(monitors, 3);
    assert_valid(monitors, 3);
    ASSERT_PLACED_AT(monitors[1], 3840, 100);
    ASSERT_PLACED_AT(monitors[2], 1920, 0);

}

/**
 * Verifies that any requested positions whatsoever produce a usable layout.
 */
void test_disp__arrange_monitors_always_valid(void) {

    srand(288);

    for (int i = 0; i < 20000; i++) {

        guac_rdp_disp_monitor monitors[6];
        memset(monitors, 0, sizeof(monitors));

        int count = 1 + rand() % 6;
        int range = (i % 10) ? 5000 : GUAC_RDP_DISP_MAX_OFFSET;

        for (int j = 0; j < count; j++) {
            monitors[j].requested_width = GUAC_RDP_DISP_MIN_SIZE + rand() % 3000;
            monitors[j].requested_height = GUAC_RDP_DISP_MIN_SIZE + rand() % 3000;
            monitors[j].requested_left = (rand() % 8) ? rand() % (2 * range) - range : INT_MIN;
            monitors[j].requested_top = rand() % (2 * range) - range;
        }

        guac_rdp_disp_arrange_monitors(monitors, count);
        assert_valid(monitors, count);

    }

}

/**
 * Verifies that offsets are converted to remote pixels and limited.
 */
void test_disp__scale_offset(void) {
    CU_ASSERT_EQUAL(guac_rdp_disp_scale_offset(-3360, 96, 168), -1920);
    CU_ASSERT_EQUAL(guac_rdp_disp_scale_offset(1920, 96, 96), 1920);
    CU_ASSERT_EQUAL(guac_rdp_disp_scale_offset(INT_MAX, 96, 96), GUAC_RDP_DISP_MAX_OFFSET);
    CU_ASSERT_EQUAL(guac_rdp_disp_scale_offset(INT_MIN, 96, 96), -GUAC_RDP_DISP_MAX_OFFSET);

    /* Neither invalid nor extreme resolutions may produce unusable offsets */
    CU_ASSERT_EQUAL(guac_rdp_disp_scale_offset(-1920, 96, 0), -1920);
    CU_ASSERT_EQUAL(guac_rdp_disp_scale_offset(1920, 0, 96), 1920);
    CU_ASSERT_EQUAL(guac_rdp_disp_scale_offset(1920, 96, -96), 1920);
    CU_ASSERT_EQUAL(guac_rdp_disp_scale_offset(INT_MAX, INT_MAX, 1), GUAC_RDP_DISP_MAX_OFFSET);
    CU_ASSERT_EQUAL(guac_rdp_disp_scale_offset(INT_MIN, INT_MAX, 1), -GUAC_RDP_DISP_MAX_OFFSET);
}

/**
 * Publishes a layout of monitors which are each 1000x1000, returning whether
 * the default layer must be sent again.
 */
static bool publish(guac_rdp_disp* disp, const int (*offsets)[2], int count) {
    guac_rect regions[4];
    for (int i = 0; i < count; i++)
        guac_rect_init(&regions[i], offsets[i][0], offsets[i][1], 1000, 1000);
    return guac_rdp_disp_set_published_monitors(disp, regions, count);
}

/**
 * Verifies that the default layer is sent again if and only if a window may
 * need something that it was not sent, and that negative left offsets are
 * translated to coordinates of the default layer.
 */
void test_disp__published_monitors_moved(void) {

    const int single[1][2]     = { { 0, 0 } };
    const int right[2][2]      = { { 0, 0 }, { 1000, 0 } };
    const int left[2][2]       = { { 0, 0 }, { -1000, 0 } };
    const int left_right[3][2] = { { 0, 0 }, { -1000, 0 }, { 1000, 0 } };

    guac_rdp_disp disp;
    memset(&disp, 0, sizeof(disp));
    pthread_mutex_init(&disp.published_lock, NULL);

    /* A monitor added to the right needs whatever is already there, as the
     * desktop may have been larger than the layout */
    CU_ASSERT_FALSE(publish(&disp, single, 1));
    CU_ASSERT_FALSE(publish(&disp, single, 1));
    CU_ASSERT_TRUE(publish(&disp, right, 2));
    CU_ASSERT_FALSE(publish(&disp, right, 2));

    /* The size of the desktop is the same, but the monitors have swapped */
    CU_ASSERT_TRUE(publish(&disp, left, 2));
    CU_ASSERT_EQUAL(disp.published_monitors[0].left, 1000);
    CU_ASSERT_EQUAL(disp.published_monitors[1].left, 0);

    CU_ASSERT_TRUE(publish(&disp, left_right, 3));
    CU_ASSERT_FALSE(publish(&disp, left_right, 3));

    /* Removing the left monitor moves both others */
    CU_ASSERT_TRUE(publish(&disp, right, 2));
    CU_ASSERT_FALSE(publish(&disp, single, 1));

    /* A monitor added to the left moves the primary monitor */
    CU_ASSERT_TRUE(publish(&disp, left, 2));

    pthread_mutex_destroy(&disp.published_lock);
    guac_mem_free(disp.published_monitors);

}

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

#include <pthread.h>
#include <string.h>

/*
 * Tests for guac_rdp_disp_should_decompose_copy(), which decides whether a
 * copy within the default layer must be sent as an image because it is not
 * entirely within one of the monitor regions published to the client.
 */

/**
 * Initializes the given display update module with the given published monitor
 * regions, each being the left, top, width and height of the monitor relative
 * to the primary monitor. The module must later be passed to free_disp().
 */
static void init_disp(guac_rdp_disp* disp, const int (*regions)[4], int count) {

    guac_rect monitors[4];

    memset(disp, 0, sizeof(*disp));
    pthread_mutex_init(&disp->published_lock, NULL);

    for (int i = 0; i < count; i++)
        guac_rect_init(&monitors[i], regions[i][0], regions[i][1],
                regions[i][2], regions[i][3]);

    guac_rdp_disp_set_published_monitors(disp, monitors, count);

}

/**
 * Frees everything allocated by init_disp().
 */
static void free_disp(guac_rdp_disp* disp) {
    pthread_mutex_destroy(&disp->published_lock);
    guac_mem_free(disp->published_monitors);
}

/**
 * Verifies that nothing is decomposed before any layout is published, nor
 * with a single monitor.
 */
void test_disp__should_decompose_copy_single_monitor(void) {

    const int regions[1][4] = { { 0, 0, 1920, 1080 } };
    guac_rdp_disp disp;

    memset(&disp, 0, sizeof(disp));
    pthread_mutex_init(&disp.published_lock, NULL);
    CU_ASSERT_FALSE(guac_rdp_disp_should_decompose_copy(&disp,
                0, 0, 500, 500, 1000, 500));
    free_disp(&disp);

    init_disp(&disp, regions, 1);
    CU_ASSERT_FALSE(guac_rdp_disp_should_decompose_copy(&disp,
                0, 0, 500, 500, 1000, 500));
    free_disp(&disp);

}

/**
 * Verifies that copies within one monitor stay copies, including those
 * touching the edge between monitors, and that copies crossing that edge or
 * leaving every monitor are decomposed.
 */
void test_disp__should_decompose_copy_side_by_side(void) {

    /* The second monitor is shorter than the first */
    const int regions[2][4] = {
        { 0,    0, 1920, 1080 },
        { 1920, 0, 1280, 720  }
    };

    guac_rdp_disp disp;
    init_disp(&disp, regions, 2);

    /* Entirely within the first monitor, and within the second */
    CU_ASSERT_FALSE(guac_rdp_disp_should_decompose_copy(&disp,
                100, 100, 200, 200, 500, 500));
    CU_ASSERT_FALSE(guac_rdp_disp_should_decompose_copy(&disp,
                1920, 0, 64, 64, 3136, 656));

    /* Last columns of the first monitor */
    CU_ASSERT_FALSE(guac_rdp_disp_should_decompose_copy(&disp,
                1856, 0, 64, 64, 0, 0));

    /* From either monitor to the other */
    CU_ASSERT_TRUE(guac_rdp_disp_should_decompose_copy(&disp,
                100, 100, 200, 200, 2000, 100));
    CU_ASSERT_TRUE(guac_rdp_disp_should_decompose_copy(&disp,
                2000, 100, 200, 200, 100, 100));

    /* Source, then destination, straddling the edge */
    CU_ASSERT_TRUE(guac_rdp_disp_should_decompose_copy(&disp,
                1800, 100, 300, 200, 2200, 100));
    CU_ASSERT_TRUE(guac_rdp_disp_should_decompose_copy(&disp,
                2200, 100, 300, 200, 1800, 100));

    /* Source below the second monitor, where no monitor exists */
    CU_ASSERT_TRUE(guac_rdp_disp_should_decompose_copy(&disp,
                2000, 700, 64, 64, 2000, 100));

    free_disp(&disp);

}

/**
 * Verifies that negative top offsets are translated to coordinates of the
 * default layer.
 */
void test_disp__should_decompose_copy_negative_top(void) {

    /* The second monitor starts 200 pixels above the first, such that the
     * first is at y = 200 of the default layer */
    const int regions[2][4] = {
        { 0,    0,    1920, 1080 },
        { 1920, -200, 1920, 1080 }
    };

    guac_rdp_disp disp;
    init_disp(&disp, regions, 2);

    CU_ASSERT_FALSE(guac_rdp_disp_should_decompose_copy(&disp,
                1920, 0, 64, 64, 2000, 1016));
    CU_ASSERT_FALSE(guac_rdp_disp_should_decompose_copy(&disp,
                0, 200, 64, 64, 100, 1216));
    CU_ASSERT_TRUE(guac_rdp_disp_should_decompose_copy(&disp,
                0, 100, 64, 64, 0, 300));
    CU_ASSERT_TRUE(guac_rdp_disp_should_decompose_copy(&disp,
                1920, 1040, 64, 64, 2000, 100));

    free_disp(&disp);

}

/**
 * Verifies that the most recently published layout is used, and that copies
 * are decomposed rather than waiting while the layout is being updated.
 */
void test_disp__should_decompose_copy_layout_update(void) {

    const int regions[2][4] = {
        { 0,    0, 1920, 1080 },
        { 1920, 0, 1920, 1080 }
    };

    guac_rect single;
    guac_rect_init(&single, 0, 0, 3840, 1080);

    guac_rdp_disp disp;
    init_disp(&disp, regions, 2);

    pthread_mutex_lock(&disp.published_lock);
    CU_ASSERT_TRUE(guac_rdp_disp_should_decompose_copy(&disp,
                0, 0, 64, 64, 128, 128));
    pthread_mutex_unlock(&disp.published_lock);

    CU_ASSERT_TRUE(guac_rdp_disp_should_decompose_copy(&disp,
                0, 0, 64, 64, 2000, 0));
    guac_rdp_disp_set_published_monitors(&disp, &single, 1);
    CU_ASSERT_FALSE(guac_rdp_disp_should_decompose_copy(&disp,
                0, 0, 64, 64, 2000, 0));

    free_disp(&disp);

}

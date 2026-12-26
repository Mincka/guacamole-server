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
#include "gdi.h"
#include "rdp.h"
#include "settings.h"

#include <CUnit/CUnit.h>
#include <freerdp/client/disp.h>
#include <freerdp/freerdp.h>
#include <guacamole/client.h>
#include <guacamole/display.h>
#include <guacamole/mem.h>
#include <guacamole/socket.h>
#include <winpr/error.h>
#include <winpr/synch.h>
#include <winpr/wtsapi.h>

#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/*
 * Tests which request monitor layouts using a simulated display update
 * channel, verifying that the layout published to the client is the one that
 * the RDP server was sent, including when several threads are involved.
 */

/**
 * The width and height of each monitor, in pixels.
 */
#define SIZE 1000

/**
 * The number of secondary monitors used to verify that large layouts can be
 * published.
 */
#define MANY_MONITORS 64

/**
 * The number of changes made by each thread of the concurrency test.
 */
#define ITERATIONS 2000

/**
 * The state of a test.
 */
typedef struct disp_test {

    /**
     * File receiving everything sent to the client.
     */
    FILE* file;

    /**
     * The socket originally associated with the client.
     */
    guac_socket* broadcast_socket;

    /**
     * The client of the simulated connection.
     */
    guac_client* client;

    /**
     * The RDP-specific data of the client.
     */
    guac_rdp_client rdp_client;

    /**
     * The settings of the simulated connection.
     */
    guac_rdp_settings settings;

    /**
     * The simulated display update channel.
     */
    DispClientContext channel;

    /**
     * Stands in for the FreeRDP instance of an established RDP session, such
     * that layouts are sent only if something has changed. It is never used.
     */
    freerdp rdp_inst;

} disp_test;

/**
 * The number of layouts received by the simulated RDP server. Written only
 * while message_lock is held.
 */
static int layouts_sent;

/**
 * The width of the desktop needed for the layout last received by the
 * simulated RDP server. Written only while message_lock is held.
 */
static int sent_width;

/**
 * The height of the desktop needed for the layout last received by the
 * simulated RDP server. Written only while message_lock is held.
 */
static int sent_height;

/**
 * The value returned by the simulated RDP server. If this is not
 * CHANNEL_RC_OK, the layout is not received.
 */
static UINT send_status;

/**
 * Simulated RDP server, which only records the size of the layout.
 */
static UINT send_monitor_layout(DispClientContext* context, UINT32 count,
        DISPLAY_CONTROL_MONITOR_LAYOUT* monitors) {

    int left = 0, top = 0, right = 0, bottom = 0;

    if (send_status != CHANNEL_RC_OK)
        return send_status;

    for (UINT32 i = 0; i < count; i++) {
        int monitor_right = monitors[i].Left + (int) monitors[i].Width;
        int monitor_bottom = monitors[i].Top + (int) monitors[i].Height;
        if (monitors[i].Left < left) left = monitors[i].Left;
        if (monitors[i].Top < top) top = monitors[i].Top;
        if (monitor_right > right) right = monitor_right;
        if (monitor_bottom > bottom) bottom = monitor_bottom;
    }

    layouts_sent++;
    sent_width = right - left;
    sent_height = bottom - top;
    return 0;

}

/**
 * Prepares a test having only a primary monitor, which the simulated RDP
 * server has already applied.
 */
static disp_test* disp_test_alloc(void) {

    disp_test* test = guac_mem_zalloc(sizeof(disp_test));

    test->file = tmpfile();
    CU_ASSERT_PTR_NOT_NULL_FATAL(test->file);

    test->client = guac_client_alloc();
    CU_ASSERT_PTR_NOT_NULL_FATAL(test->client);

    /* Write all instructions to the file rather than to connected users */
    test->broadcast_socket = test->client->socket;
    test->client->socket = guac_socket_open(dup(fileno(test->file)));
    test->client->data = &test->rdp_client;

    pthread_mutexattr_init(&test->rdp_client.attributes);
    pthread_mutexattr_settype(&test->rdp_client.attributes, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&test->rdp_client.message_lock, &test->rdp_client.attributes);
    pthread_mutex_init(&test->rdp_client.gdi_modified_lock, NULL);
    test->rdp_client.input_event_queued = CreateEvent(NULL, TRUE, FALSE, NULL);
    test->rdp_client.display = guac_display_alloc(test->client);
    test->rdp_client.disp = guac_rdp_disp_alloc(test->client);

    test->settings.resize_method = GUAC_RESIZE_DISPLAY_UPDATE;
    test->settings.max_secondary_monitors = 3;

    test->channel.SendMonitorLayout = send_monitor_layout;
    test->rdp_client.disp->disp = &test->channel;

    layouts_sent = 0;
    send_status = CHANNEL_RC_OK;
    test->rdp_client.disp->last_request = 0;
    guac_rdp_disp_set_size(test->rdp_client.disp, &test->settings,
            &test->rdp_inst, SIZE, SIZE, 0, 0, 0);
    guac_rdp_disp_desktop_resized(test->rdp_client.disp, SIZE, SIZE);
    CU_ASSERT_EQUAL_FATAL(layouts_sent, 1);

    return test;

}

/**
 * Frees everything allocated by disp_test_alloc().
 */
static void disp_test_free(disp_test* test) {

    guac_rdp_disp_free(test->rdp_client.disp);
    guac_display_free(test->rdp_client.display);

    guac_socket_free(test->client->socket);
    test->client->socket = test->broadcast_socket;
    guac_client_free(test->client);

    CloseHandle(test->rdp_client.input_event_queued);
    pthread_mutex_destroy(&test->rdp_client.gdi_modified_lock);
    pthread_mutex_destroy(&test->rdp_client.message_lock);
    pthread_mutexattr_destroy(&test->rdp_client.attributes);
    fclose(test->file);
    guac_mem_free(test);

}

/**
 * Requests that the monitor with the given index be placed at the given
 * offset, or that it be closed if the given size is 0. The request is sent
 * immediately only if requested, and otherwise is delayed as it would be if
 * another had just been sent.
 */
static void request(disp_test* test, bool now, int index, int size, int left) {
    guac_rdp_disp* disp = test->rdp_client.disp;
    disp->last_request = now ? 0 : guac_timestamp_current();
    guac_rdp_disp_set_size(disp, &test->settings, &test->rdp_inst, size, size,
            index, 0, left);
}

/**
 * Asserts that the layout last published has the given number of monitors, and
 * that it is also the last layout received by the client.
 */
static void assert_published(disp_test* test, int count) {

    guac_rdp_disp* disp = test->rdp_client.disp;
    CU_ASSERT_EQUAL(disp->published_monitors_count, count);

    guac_socket_flush(test->client->socket);

    CU_ASSERT_EQUAL_FATAL(fseek(test->file, 0, SEEK_END), 0);
    long length = ftell(test->file);
    char* data = guac_mem_zalloc(length + 1);
    CU_ASSERT_EQUAL_FATAL(fseek(test->file, 0, SEEK_SET), 0);
    CU_ASSERT_EQUAL_FATAL(fread(data, 1, length, test->file), length);

    char* last = NULL;
    char* current = data;
    while ((current = strstr(current, "15.multimon-layout,")) != NULL)
        last = current++;
    CU_ASSERT_PTR_NOT_NULL_FATAL(last);

    /* Offsets within the instruction are relative to the primary monitor,
     * which is always the first */
    for (int i = 0; i < count; i++) {
        char expected[128];
        snprintf(expected, sizeof(expected), "\"%d\": {\"left\":%d,\"top\":%d,", i,
                disp->published_monitors[i].left - disp->published_monitors[0].left,
                disp->published_monitors[i].top - disp->published_monitors[0].top);
        CU_ASSERT_PTR_NOT_NULL(strstr(last, expected));
    }

    char unexpected[16];
    snprintf(unexpected, sizeof(unexpected), "\"%d\":", count);
    CU_ASSERT_PTR_NULL(strstr(last, unexpected));

    guac_mem_free(data);

}

/**
 * Verifies that a change which has not been sent to the RDP server is not
 * published when the RDP server applies an earlier change.
 */
void test_disp__publish_only_sent(void) {

    disp_test* test = disp_test_alloc();
    assert_published(test, 1);

    /* The client knows nothing of the new monitor until it exists */
    request(test, true, 1, SIZE, -SIZE);
    CU_ASSERT_EQUAL(layouts_sent, 2);
    assert_published(test, 1);

    /* The monitor is closed again before the RDP server has added it */
    request(test, false, 1, 0, 0);
    CU_ASSERT_EQUAL(layouts_sent, 2);
    guac_rdp_disp_desktop_resized(test->rdp_client.disp, SIZE * 2, SIZE);
    assert_published(test, 2);

    /* The monitor is opened again before its removal is sent. The RDP server
     * has nothing to do, but the new window has not been sent anything. */
    guac_rdp_gdi_clear_modified(&test->rdp_client);
    request(test, true, 1, SIZE, -SIZE);
    CU_ASSERT_EQUAL(layouts_sent, 3);
    assert_published(test, 2);
    CU_ASSERT_TRUE(guac_rdp_gdi_clear_modified(&test->rdp_client));

    /* The RDP client thread is woken to notify the render thread */
    CU_ASSERT_EQUAL(WaitForSingleObject(test->rdp_client.input_event_queued, 0),
            WAIT_OBJECT_0);

    /* Nothing is sent if nothing has changed */
    request(test, true, 1, SIZE, -SIZE);
    CU_ASSERT_EQUAL(layouts_sent, 3);
    test->rdp_client.disp->last_request = 0;
    guac_rdp_disp_update_size(test->rdp_client.disp, &test->settings,
            &test->rdp_inst);
    CU_ASSERT_EQUAL(layouts_sent, 3);
    CU_ASSERT_FALSE(guac_rdp_gdi_clear_modified(&test->rdp_client));

    disp_test_free(test);

}

/**
 * Verifies that a layout is published without waiting for the RDP server if
 * the desktop already has the size needed, even if another layout was
 * published last.
 */
void test_disp__publish_same_size(void) {

    disp_test* test = disp_test_alloc();

    request(test, true, 1, SIZE, SIZE);
    guac_rdp_disp_desktop_resized(test->rdp_client.disp, SIZE * 2, SIZE);
    guac_rdp_gdi_clear_modified(&test->rdp_client);

    /* The monitors swap places */
    request(test, true, 1, SIZE, -SIZE);
    assert_published(test, 2);
    CU_ASSERT_EQUAL(test->rdp_client.disp->published_monitors[0].left, SIZE);
    CU_ASSERT_TRUE(guac_rdp_gdi_clear_modified(&test->rdp_client));
    CU_ASSERT_FALSE(guac_rdp_gdi_clear_modified(&test->rdp_client));

    /* The RDP server reports the size of an earlier layout after a newer
     * layout has been sent */
    request(test, true, 1, 0, 0);
    guac_rdp_disp_desktop_resized(test->rdp_client.disp, SIZE * 2, SIZE);
    assert_published(test, 1);
    request(test, true, 1, SIZE, -SIZE);
    assert_published(test, 2);
    CU_ASSERT_TRUE(guac_rdp_gdi_clear_modified(&test->rdp_client));

    disp_test_free(test);

}

/**
 * Verifies that a layout which could not be sent to the RDP server is neither
 * published nor taken as the layout of the desktop.
 */
void test_disp__publish_not_sent(void) {

    disp_test* test = disp_test_alloc();

    request(test, true, 1, SIZE, SIZE);
    guac_rdp_disp_desktop_resized(test->rdp_client.disp, SIZE * 2, SIZE);
    guac_rdp_gdi_clear_modified(&test->rdp_client);

    /* The monitors would swap places, which needs no resize */
    send_status = ERROR_INTERNAL_ERROR;
    request(test, true, 1, SIZE, -SIZE);
    send_status = CHANNEL_RC_OK;

    CU_ASSERT_EQUAL(layouts_sent, 2);
    assert_published(test, 2);
    CU_ASSERT_EQUAL(test->rdp_client.disp->published_monitors[0].left, 0);
    CU_ASSERT_EQUAL(test->rdp_client.disp->sent_monitors[1].left_offset, SIZE);
    CU_ASSERT_FALSE(guac_rdp_gdi_clear_modified(&test->rdp_client));

    /* A resize of the desktop publishes what the RDP server was sent */
    guac_rdp_disp_desktop_resized(test->rdp_client.disp, SIZE * 2, SIZE);
    CU_ASSERT_EQUAL(test->rdp_client.disp->published_monitors[0].left, 0);

    disp_test_free(test);

}

/**
 * Verifies that nothing is sent nor published once the display update channel
 * has been closed, as the display may then be freed.
 */
void test_disp__channel_closed(void) {

    disp_test* test = disp_test_alloc();

    request(test, true, 1, SIZE, SIZE);
    guac_rdp_disp_desktop_resized(test->rdp_client.disp, SIZE * 2, SIZE);

    pthread_mutex_lock(&test->rdp_client.message_lock);
    guac_rdp_disp_channel_closed(test->rdp_client.disp);
    pthread_mutex_unlock(&test->rdp_client.message_lock);

    request(test, true, 1, SIZE, -SIZE);
    CU_ASSERT_EQUAL(layouts_sent, 2);
    CU_ASSERT_EQUAL(test->rdp_client.disp->published_monitors[0].left, 0);

    disp_test_free(test);

}

/**
 * Verifies that a layout having far more monitors than is practical can be
 * published.
 */
void test_disp__publish_many_monitors(void) {

    disp_test* test = disp_test_alloc();
    test->settings.max_secondary_monitors = MANY_MONITORS;

    /* Use the longest possible value for each offset */
    for (int i = 1; i <= MANY_MONITORS; i++)
        request(test, true, i, SIZE, -GUAC_RDP_DISP_MAX_OFFSET);

    CU_ASSERT_EQUAL(layouts_sent, MANY_MONITORS + 1);
    guac_rdp_disp_desktop_resized(test->rdp_client.disp, sent_width, sent_height);
    assert_published(test, MANY_MONITORS + 1);

    disp_test_free(test);

}

/**
 * The parameters of user_thread().
 */
typedef struct user_thread_params {

    /**
     * The test that the thread is part of.
     */
    disp_test* test;

    /**
     * The seed of the sequence of changes made by the thread.
     */
    unsigned int seed;

} user_thread_params;

/**
 * Thread which repeatedly adds, moves and removes monitors, as the thread of a
 * user would.
 */
static void* user_thread(void* data) {

    user_thread_params* params = (user_thread_params*) data;
    disp_test* test = params->test;
    unsigned int seed = params->seed;

    for (int i = 0; i < ITERATIONS; i++) {
        int index = 1 + rand_r(&seed) % 3;
        int size = rand_r(&seed) % 3 ? SIZE : 0;
        int left = (rand_r(&seed) % 5 - 2) * SIZE;
        guac_rdp_disp_set_size(test->rdp_client.disp, &test->settings,
                &test->rdp_inst, size, size, index, 0, left);
    }

    return NULL;

}

/**
 * Verifies that the client ends up with the layout last sent to the RDP server
 * if monitors change while the RDP client thread applies earlier changes. This
 * is also intended to be run using ThreadSanitizer.
 */
void test_disp__concurrent_changes(void) {

    disp_test* test = disp_test_alloc();
    guac_rdp_client* rdp_client = &test->rdp_client;
    guac_rdp_disp* disp = rdp_client->disp;

    pthread_t users[2];
    user_thread_params params[2] = { { test, 1 }, { test, 2 } };
    for (int i = 0; i < 2; i++)
        CU_ASSERT_EQUAL_FATAL(pthread_create(&users[i], NULL, user_thread, &params[i]), 0);

    /* Do as the RDP client thread does, without limiting how often updates
     * may be sent */
    for (int i = 0; i < ITERATIONS; i++) {

        pthread_mutex_lock(&disp->lock);
        disp->last_request = 0;
        pthread_mutex_unlock(&disp->lock);
        guac_rdp_disp_update_size(disp, &test->settings, &test->rdp_inst);

        /* FreeRDP callbacks are invoked with message_lock held */
        pthread_mutex_lock(&rdp_client->message_lock);
        guac_rdp_disp_desktop_resized(disp, sent_width, sent_height);
        pthread_mutex_unlock(&rdp_client->message_lock);

        guac_rdp_disp_should_decompose_copy(disp, 0, 0, 64, 64, SIZE, 0);
        guac_rdp_gdi_clear_modified(rdp_client);

    }

    for (int i = 0; i < 2; i++)
        pthread_join(users[i], NULL);

    /* Send and apply whatever remains */
    disp->last_request = 0;
    guac_rdp_disp_update_size(disp, &test->settings, &test->rdp_inst);
    guac_rdp_disp_desktop_resized(disp, sent_width, sent_height);

    CU_ASSERT_EQUAL(disp->sent_monitors_count, disp->monitors_count);
    CU_ASSERT_EQUAL(memcmp(disp->sent_monitors, disp->monitors,
                disp->monitors_count * sizeof(guac_rdp_disp_monitor)), 0);
    assert_published(test, disp->monitors_count);

    disp_test_free(test);

}

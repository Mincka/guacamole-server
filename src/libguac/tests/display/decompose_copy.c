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

#include "display-plan.h"
#include "display-priv.h"

#include <CUnit/CUnit.h>
#include <guacamole/client.h>
#include <guacamole/display.h>
#include <guacamole/fifo.h>
#include <guacamole/layer.h>
#include <guacamole/rect.h>
#include <guacamole/socket.h>

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/*
 * Tests which render frames with guac_display and verify whether content that
 * has moved is sent as a "copy" from the previous frame or as an "img", with
 * and without a callback set using
 * guac_display_set_should_decompose_copy_handler().
 */

/**
 * The size of the square block of image data drawn by these tests, matching
 * the size of the blocks that guac_display considers for copies.
 */
#define BLOCK_SIZE GUAC_DISPLAY_CELL_SIZE

/**
 * The X coordinate of the boundary between the two simulated monitors.
 */
#define MONITOR_EDGE (BLOCK_SIZE * 4)

/**
 * The maximum number of instruction elements examined by count_instructions().
 */
#define MAX_ELEMENTS 16

/**
 * The number of relevant instructions sent for a frame.
 */
typedef struct instruction_counts {

    /**
     * The number of copies from the previous frame of the default layer.
     */
    int copies;

    /**
     * The number of images.
     */
    int images;

} instruction_counts;

/**
 * Callback for guac_display_set_should_decompose_copy_handler() which requires
 * an image if the source and destination are on different sides of
 * MONITOR_EDGE.
 */
static bool crosses_edge(void* closure, int src_x, int src_y,
        int width, int height, int dst_x, int dst_y) {
    return (src_x < MONITOR_EDGE) != (dst_x < MONITOR_EDGE);
}

/**
 * Draws the given number of horizontally-adjacent blocks of detailed image
 * data. The image data of each block differs, but is otherwise the same each
 * time this function is called.
 */
static void draw_blocks(guac_display_layer_raw_context* context, int left, int count) {

    uint32_t value = 1;

    for (int block = 0; block < count; block++) {
        for (int y = 0; y < BLOCK_SIZE; y++) {
            uint32_t* row = (uint32_t*) (context->buffer + y * context->stride);
            for (int x = 0; x < BLOCK_SIZE; x++) {
                value = value * 1103515245 + 12345;
                row[left + block * BLOCK_SIZE + x] = 0xFF000000 | (value >> 8);
            }
        }
    }

    guac_rect drawn;
    guac_rect_init(&drawn, left, 0, count * BLOCK_SIZE, BLOCK_SIZE);
    guac_rect_extend(&context->dirty, &drawn);

}

/**
 * Clears the given number of horizontally-adjacent blocks to black.
 */
static void clear_blocks(guac_display_layer_raw_context* context, int left, int count) {

    for (int y = 0; y < BLOCK_SIZE; y++)
        memset(context->buffer + y * context->stride + left * GUAC_DISPLAY_LAYER_RAW_BPP,
                0, count * BLOCK_SIZE * GUAC_DISPLAY_LAYER_RAW_BPP);

    guac_rect cleared;
    guac_rect_init(&cleared, left, 0, count * BLOCK_SIZE, BLOCK_SIZE);
    guac_rect_extend(&context->dirty, &cleared);

}

/**
 * Ends the current frame, waiting for everything in that frame to be sent.
 */
static void finish_frame(guac_display* display) {

    guac_display_end_frame(display);

    /* Wait up to 10 seconds */
    for (int i = 0; i < 10000; i++) {

        guac_fifo_lock(&display->ops);
        int busy = (display->ops.state.value & GUAC_FIFO_STATE_NONEMPTY)
            || display->active_workers;
        guac_fifo_unlock(&display->ops);

        if (!busy)
            return;

        usleep(1000);

    }

    CU_FAIL_FATAL("Frame was not completed.");

}

/**
 * Counts the instructions within the given file, starting at the given offset,
 * which copy from the given layer or send an image.
 */
static instruction_counts count_instructions(FILE* file, long offset, int copy_source) {

    instruction_counts counts = { 0 };

    CU_ASSERT_EQUAL_FATAL(fseek(file, 0, SEEK_END), 0);
    long length = ftell(file) - offset;
    CU_ASSERT_FATAL(length > 0);

    char* data = malloc(length + 1);
    CU_ASSERT_PTR_NOT_NULL_FATAL(data);
    CU_ASSERT_EQUAL_FATAL(fseek(file, offset, SEEK_SET), 0);
    CU_ASSERT_EQUAL_FATAL(fread(data, 1, length, file), length);
    data[length] = '\0';

    /* All data sent by guac_display is ASCII, thus the length of each element
     * is also its length in bytes */
    char* elements[MAX_ELEMENTS];
    int count = 0;
    char* current = data;
    while (current < data + length) {

        char* value;
        long element_length = strtol(current, &value, 10);
        CU_ASSERT_EQUAL_FATAL(*value, '.');
        value++;

        char* terminator = value + element_length;
        CU_ASSERT_FATAL(terminator < data + length);
        bool last = (*terminator == ';');
        *terminator = '\0';

        if (count < MAX_ELEMENTS)
            elements[count++] = value;

        if (last) {
            if (strcmp(elements[0], "img") == 0)
                counts.images++;
            else if (strcmp(elements[0], "copy") == 0
                    && count > 1 && atoi(elements[1]) == copy_source)
                counts.copies++;
            count = 0;
        }

        current = terminator + 1;

    }

    free(data);
    return counts;

}

/**
 * Renders a frame containing the given number of blocks at the given position,
 * followed by a frame in which those blocks have moved, returning the relevant
 * instructions sent for the second frame.
 *
 * @param handler
 *     The callback to set, or NULL if no callback should be set.
 *
 * @param from
 *     The X coordinate of the blocks in the first frame.
 *
 * @param to
 *     The X coordinate of the blocks in the second frame, or -1 if they should
 *     become the mouse cursor instead of being drawn to the default layer.
 *
 * @param count
 *     The number of blocks.
 *
 * @param resend
 *     Whether guac_display_resend_default_layer() should be called before the
 *     second frame.
 */
static instruction_counts move_blocks_resend(
        guac_display_should_decompose_copy_handler* handler,
        int from, int to, int count, bool resend) {

    FILE* file = tmpfile();
    CU_ASSERT_PTR_NOT_NULL_FATAL(file);

    guac_client* client = guac_client_alloc();
    CU_ASSERT_PTR_NOT_NULL_FATAL(client);

    /* Write all instructions to the file rather than to connected users */
    guac_socket* broadcast_socket = client->socket;
    guac_socket* file_socket = guac_socket_open(dup(fileno(file)));
    CU_ASSERT_PTR_NOT_NULL_FATAL(file_socket);
    client->socket = file_socket;

    guac_display* display = guac_display_alloc(client);
    guac_display_set_should_decompose_copy_handler(display, handler, NULL);

    guac_display_layer* layer = guac_display_default_layer(display);
    guac_display_layer_resize(layer, MONITOR_EDGE * 2, BLOCK_SIZE);

    /* First frame */
    guac_display_layer_raw_context* context = guac_display_layer_open_raw(layer);
    draw_blocks(context, from, count);
    guac_display_layer_close_raw(layer, context);
    finish_frame(display);

    CU_ASSERT_EQUAL_FATAL(fseek(file, 0, SEEK_END), 0);
    long offset = ftell(file);

    /* Second frame */
    context = guac_display_layer_open_raw(layer);
    clear_blocks(context, from, count);
    if (to >= 0)
        draw_blocks(context, to, count);
    guac_display_layer_close_raw(layer, context);

    if (to < 0) {
        guac_display_layer* cursor = guac_display_cursor(display);
        guac_display_layer_resize(cursor, count * BLOCK_SIZE, BLOCK_SIZE);
        context = guac_display_layer_open_raw(cursor);
        draw_blocks(context, 0, count);
        guac_display_layer_close_raw(cursor, context);
    }

    if (resend)
        guac_display_resend_default_layer(display);

    finish_frame(display);

    int copy_source = layer->last_frame_buffer->index;
    guac_display_free(display);

    instruction_counts counts = count_instructions(file, offset, copy_source);

    client->socket = broadcast_socket;
    guac_socket_free(file_socket);
    guac_client_free(client);
    fclose(file);

    return counts;

}

/**
 * Equivalent to move_blocks_resend() without sending the default layer again.
 */
static instruction_counts move_blocks(
        guac_display_should_decompose_copy_handler* handler,
        int from, int to, int count) {
    return move_blocks_resend(handler, from, to, count, false);
}

/**
 * Verifies that moved content is sent as a copy if there is no callback,
 * regardless of where it moves. The other tests are meaningful only if this is
 * the case.
 */
void test_display__decompose_copy_no_handler(void) {

    instruction_counts counts = move_blocks(NULL, BLOCK_SIZE, MONITOR_EDGE + BLOCK_SIZE, 1);
    CU_ASSERT_EQUAL(counts.copies, 1);
    CU_ASSERT_EQUAL(counts.images, 0);

    counts = move_blocks(NULL, BLOCK_SIZE, -1, 1);
    CU_ASSERT_EQUAL(counts.copies, 1);
    CU_ASSERT_EQUAL(counts.images, 0);

}

/**
 * Verifies that copies allowed by the callback are still sent as copies.
 */
void test_display__decompose_copy_allowed(void) {

    instruction_counts counts = move_blocks(crosses_edge, 0, BLOCK_SIZE * 2, 1);
    CU_ASSERT_EQUAL(counts.copies, 1);
    CU_ASSERT_EQUAL(counts.images, 0);

}

/**
 * Verifies that copies refused by the callback are sent as images, including
 * where several adjacent copies have been combined.
 */
void test_display__decompose_copy_refused(void) {

    instruction_counts counts = move_blocks(crosses_edge, BLOCK_SIZE, MONITOR_EDGE + BLOCK_SIZE, 1);
    CU_ASSERT_EQUAL(counts.copies, 0);
    CU_ASSERT_EQUAL(counts.images, 1);

    counts = move_blocks(crosses_edge, 0, MONITOR_EDGE + BLOCK_SIZE, 2);
    CU_ASSERT_EQUAL(counts.copies, 0);
    CU_ASSERT(counts.images >= 1);

}

/**
 * Verifies that nothing is copied from the default layer to the mouse cursor
 * if there is a callback, even if the coordinates of that copy would be
 * allowed within the default layer.
 */
void test_display__decompose_copy_cursor(void) {

    instruction_counts counts = move_blocks(crosses_edge, BLOCK_SIZE, -1, 1);
    CU_ASSERT_EQUAL(counts.copies, 0);
    CU_ASSERT_EQUAL(counts.images, 1);

}

/**
 * Returns the number of pixels of the default layer covered by the operations
 * planned for the next frame, which never overlap.
 */
static size_t get_planned_area(guac_display* display) {

    size_t area = 0;

    guac_rwlock_acquire_write_lock(&display->pending_frame.lock);
    guac_rwlock_acquire_read_lock(&display->last_frame.lock);

    guac_display_plan* plan = PFW_LFR_guac_display_plan_create(display);
    if (plan != NULL) {

        for (size_t i = 0; i < plan->length; i++) {
            guac_display_plan_operation* op = &plan->ops[i];
            if (op->layer == display->default_layer
                    && op->type != GUAC_DISPLAY_PLAN_OPERATION_NOP)
                area += (size_t) guac_rect_width(&op->dest) * guac_rect_height(&op->dest);
        }

        guac_display_plan_free(plan);

    }

    guac_rwlock_release_lock(&display->last_frame.lock);
    guac_rwlock_release_lock(&display->pending_frame.lock);

    return area;

}

/**
 * Verifies that guac_display_resend_default_layer() causes the next frame, and
 * only the next frame, to contain the whole default layer even if nothing has
 * changed.
 */
void test_display__resend_default_layer_unchanged(void) {

    guac_client* client = guac_client_alloc();
    CU_ASSERT_PTR_NOT_NULL_FATAL(client);
    guac_display* display = guac_display_alloc(client);

    guac_display_layer* layer = guac_display_default_layer(display);
    guac_display_layer_resize(layer, MONITOR_EDGE * 2, BLOCK_SIZE);

    guac_display_layer_raw_context* context = guac_display_layer_open_raw(layer);
    draw_blocks(context, BLOCK_SIZE, 1);
    guac_display_layer_close_raw(layer, context);
    finish_frame(display);

    CU_ASSERT_EQUAL(get_planned_area(display), 0);

    guac_display_resend_default_layer(display);
    CU_ASSERT_EQUAL(get_planned_area(display), MONITOR_EDGE * 2 * BLOCK_SIZE);

    CU_ASSERT_EQUAL(get_planned_area(display), 0);

    guac_display_free(display);
    guac_client_free(client);

}

/**
 * Verifies that nothing is copied from the previous frame if the default layer
 * is being sent again, even if such a copy would otherwise be allowed.
 */
void test_display__resend_default_layer_no_copies(void) {

    instruction_counts counts = move_blocks_resend(crosses_edge, 0, BLOCK_SIZE * 2, 1, true);
    CU_ASSERT_EQUAL(counts.copies, 0);
    CU_ASSERT(counts.images >= 1);

}

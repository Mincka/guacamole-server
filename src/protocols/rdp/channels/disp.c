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
#include "plugins/channels.h"
#include "fs.h"
#include "gdi.h"
#include "rdp.h"
#include "settings.h"

#include <freerdp/client/disp.h>
#include <freerdp/freerdp.h>
#include <freerdp/event.h>
#include <guacamole/client.h>
#include <guacamole/display.h>
#include <guacamole/mem.h>
#include <guacamole/protocol.h>
#include <guacamole/protocol-constants.h>
#include <guacamole/rect.h>
#include <guacamole/timestamp.h>

#include <winpr/synch.h>
#include <winpr/wtsapi.h>

#include <limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

guac_rdp_disp* guac_rdp_disp_alloc(guac_client* client) {

    guac_rdp_disp* disp = guac_mem_alloc(sizeof(guac_rdp_disp));
    disp->client = client;
    pthread_mutex_init(&disp->lock, NULL);

    /* Not yet connected */
    disp->disp = NULL;

    /* No requests have been made */
    disp->last_request = guac_timestamp_current();
    disp->reconnect_needed = 0;
    disp->resize_needed = false;

    /* Init first monitor */
    disp->monitors = guac_mem_alloc(sizeof(guac_rdp_disp_monitor));
    disp->monitors[0].requested_width  = 0;
    disp->monitors[0].requested_height = 0;
    disp->monitors[0].x_position  = 0;
    disp->monitors[0].requested_top  = 0;
    disp->monitors[0].requested_left = 0;
    disp->monitors[0].top_offset  = 0;
    disp->monitors[0].left_offset = 0;
    disp->monitors_count = 1;

    /* Nothing has been sent to or received from the RDP server */
    disp->sent_monitors = NULL;
    disp->sent_monitors_count = 0;
    disp->desktop_width = 0;
    disp->desktop_height = 0;
    disp->windows_changed = false;
    disp->sent_windows_changed = false;

    /* No layout has been published to the client */
    disp->published_monitors = NULL;
    disp->published_monitors_count = 0;
    pthread_mutex_init(&disp->published_lock, NULL);

    return disp;

}

void guac_rdp_disp_free(guac_rdp_disp* disp) {
    pthread_mutex_destroy(&disp->published_lock);
    pthread_mutex_destroy(&disp->lock);
    guac_mem_free(disp->published_monitors);
    guac_mem_free(disp->sent_monitors);
    guac_mem_free(disp->monitors);
    guac_mem_free(disp);
}

/**
 * Callback which associates handlers specific to Guacamole with the
 * DispClientContext instance allocated by FreeRDP to deal with received
 * Display Update (client-initiated dynamic display resizing) messages.
 *
 * This function is called whenever a channel connects via the PubSub event
 * system within FreeRDP, but only has any effect if the connected channel is
 * the Display Update channel. This specific callback is registered with the
 * PubSub system of the relevant rdpContext when guac_rdp_disp_load_plugin() is
 * called.
 *
 * @param context
 *     The rdpContext associated with the active RDP session.
 *
 * @param args
 *     Event-specific arguments, mainly the name of the channel, and a
 *     reference to the associated plugin loaded for that channel by FreeRDP.
 */
static void guac_rdp_disp_channel_connected(rdpContext* context,
        ChannelConnectedEventArgs* args) {

    guac_client* client = ((rdp_freerdp_context*) context)->client;
    guac_rdp_client* rdp_client = (guac_rdp_client*) client->data;
    guac_rdp_disp* guac_disp = rdp_client->disp;

    /* Ignore connection event if it's not for the Display Update channel */
    if (strcmp(args->name, DISP_DVC_CHANNEL_NAME) != 0)
        return;

    /* Init module with current display size */
    guac_rdp_disp_set_size(guac_disp, rdp_client->settings,
            context->instance, guac_rdp_get_width(context->instance),
            guac_rdp_get_height(context->instance), 0, 0, 0);

    /* Store reference to the display update plugin once it's connected */
    DispClientContext* disp = (DispClientContext*) args->pInterface;
    pthread_mutex_lock(&guac_disp->lock);
    guac_disp->disp = disp;
    pthread_mutex_unlock(&guac_disp->lock);

    guac_client_log(client, GUAC_LOG_DEBUG, "Display update channel "
            "will be used for display size changes.");

}

/**
 * Callback which disassociates Guacamole from the DispClientContext instance
 * that was originally allocated by FreeRDP and is about to be deallocated.
 *
 * This function is called whenever a channel disconnects via the PubSub event
 * system within FreeRDP, but only has any effect if the disconnected channel
 * is the Display Update channel. This specific callback is registered with the
 * PubSub system of the relevant rdpContext when guac_rdp_disp_load_plugin() is
 * called.
 *
 * @param context
 *     The rdpContext associated with the active RDP session.
 *
 * @param args
 *     Event-specific arguments, mainly the name of the channel, and a
 *     reference to the associated plugin loaded for that channel by FreeRDP.
 */
static void guac_rdp_disp_channel_disconnected(rdpContext* context,
        ChannelDisconnectedEventArgs* args) {

    guac_client* client = ((rdp_freerdp_context*) context)->client;
    guac_rdp_client* rdp_client = (guac_rdp_client*) client->data;
    guac_rdp_disp* guac_disp = rdp_client->disp;

    /* Ignore disconnection event if it's not for the Display Update channel */
    if (strcmp(args->name, DISP_DVC_CHANNEL_NAME) != 0)
        return;

    /* Channel is no longer connected */
    pthread_mutex_lock(&guac_disp->lock);
    guac_disp->disp = NULL;
    pthread_mutex_unlock(&guac_disp->lock);

    guac_client_log(client, GUAC_LOG_DEBUG, "Display update channel "
            "disconnected.");

}

void guac_rdp_disp_load_plugin(rdpContext* context) {

    /* Subscribe to and handle channel connected events */
    PubSub_SubscribeChannelConnected(context->pubSub,
        (pChannelConnectedEventHandler) guac_rdp_disp_channel_connected);

    /* Subscribe to and handle channel disconnected events */
    PubSub_SubscribeChannelDisconnected(context->pubSub,
            (pChannelDisconnectedEventHandler) guac_rdp_disp_channel_disconnected);

    /* Add "disp" channel */
    guac_freerdp_dynamic_channel_collection_add(context->settings, "disp", NULL);

}

/**
 * Reallocates the monitors to the given size. The lock of the display update
 * module must be held.
 *
 * @param disp
 *     The display update module to reallocate.
 *
 * @param requested_monitors
 *     The number of monitors to allocate.
 */
static void guac_rdp_disp_realloc_monitors(guac_rdp_disp* disp,
        int requested_monitors) {

    /* No need to reallocate if the number of monitors is unchanged */
    if (disp->monitors_count == requested_monitors)
        return;

    disp->monitors = guac_mem_realloc(disp->monitors,
            requested_monitors * sizeof(guac_rdp_disp_monitor));

    disp->monitors_count = requested_monitors;

}

int guac_rdp_disp_scale_offset(int offset, int resolution,
        int optimal_resolution) {

    if (offset > GUAC_RDP_DISP_MAX_OFFSET)
        offset = GUAC_RDP_DISP_MAX_OFFSET;
    else if (offset < -GUAC_RDP_DISP_MAX_OFFSET)
        offset = -GUAC_RDP_DISP_MAX_OFFSET;

    /* Resolutions are provided by the client and are not necessarily valid */
    if (resolution <= 0 || optimal_resolution <= 0)
        return offset;

    long long scaled = (long long) offset * resolution / optimal_resolution;

    if (scaled > GUAC_RDP_DISP_MAX_OFFSET)
        return GUAC_RDP_DISP_MAX_OFFSET;

    if (scaled < -GUAC_RDP_DISP_MAX_OFFSET)
        return -GUAC_RDP_DISP_MAX_OFFSET;

    return (int) scaled;

}

/**
 * Returns the region occupied by the given monitor, relative to the top-left
 * corner of the primary monitor.
 *
 * @param monitor
 *     The monitor to return the region of.
 *
 * @return
 *     The region occupied by the given monitor.
 */
static guac_rect guac_rdp_disp_get_region(const guac_rdp_disp_monitor* monitor) {
    guac_rect region;
    guac_rect_init(&region, monitor->left_offset, monitor->top_offset,
            monitor->requested_width, monitor->requested_height);
    return region;
}

/**
 * Returns the smallest rectangle containing all given rectangles.
 *
 * @param rects
 *     The rectangles that must be contained.
 *
 * @param count
 *     The number of rectangles.
 *
 * @return
 *     The smallest rectangle containing all given rectangles.
 */
static guac_rect guac_rdp_disp_get_bounds(const guac_rect* rects, int count) {

    guac_rect bounds = { 0 };
    for (int i = 0; i < count; i++)
        guac_rect_extend(&bounds, &rects[i]);

    return bounds;

}

/**
 * Returns the given value, limited to the given range.
 *
 * @param value
 *     The value to limit.
 *
 * @param min
 *     The smallest value to return.
 *
 * @param max
 *     The largest value to return.
 *
 * @return
 *     The value within the given range that is closest to the given value.
 */
static int guac_rdp_disp_clamp(int value, int min, int max) {
    return value < min ? min : (value > max ? max : value);
}

/**
 * Places the given monitor at the free position closest to the given position
 * where it touches at least one of the monitors that have already been placed
 * and does not overlap any of them.
 *
 * @param monitor
 *     The monitor to place.
 *
 * @param left
 *     The desired left offset of the monitor.
 *
 * @param top
 *     The desired top offset of the monitor.
 *
 * @param placed
 *     The regions of all monitors that have already been placed.
 *
 * @param placed_count
 *     The number of monitors that have already been placed. There must be at
 *     least one.
 */
static void guac_rdp_disp_place_monitor(guac_rdp_disp_monitor* monitor,
        int left, int top, const guac_rect* placed, int placed_count) {

    int width = monitor->requested_width;
    int height = monitor->requested_height;
    long long best_distance = LLONG_MAX;

    for (int i = 0; i < placed_count; i++) {

        const guac_rect* other = &placed[i];

        /* When moved along the side of another monitor, the monitor must
         * still touch that side */
        int side_left = guac_rdp_disp_clamp(left, other->left - width + 1, other->right - 1);
        int side_top = guac_rdp_disp_clamp(top, other->top - height + 1, other->bottom - 1);

        const int candidates[4][2] = {
            { other->right,         side_top              },
            { other->left - width,  side_top              },
            { side_left,            other->bottom         },
            { side_left,            other->top - height   }
        };

        for (int j = 0; j < 4; j++) {

            guac_rect candidate;
            guac_rect_init(&candidate, candidates[j][0], candidates[j][1],
                    width, height);

            /* There is always at least one candidate which does not overlap
             * anything: that beyond the right side of the rightmost monitor */
            bool overlaps = false;
            for (int k = 0; k < placed_count && !overlaps; k++)
                overlaps = guac_rect_intersects(&candidate, &placed[k]);

            if (overlaps)
                continue;

            long long x_distance = (long long) candidate.left - left;
            long long y_distance = (long long) candidate.top - top;
            long long distance = x_distance * x_distance + y_distance * y_distance;

            if (distance < best_distance) {
                best_distance = distance;
                monitor->left_offset = candidate.left;
                monitor->top_offset = candidate.top;
            }

        }

    }

}

void guac_rdp_disp_arrange_monitors(guac_rdp_disp_monitor* monitors, int count) {

    if (count < 1)
        return;

    guac_rdp_disp_monitor* primary = &monitors[0];
    primary->left_offset = 0;
    primary->top_offset = 0;

    guac_rect* placed = guac_mem_alloc(count, sizeof(guac_rect));
    bool* done = guac_mem_zalloc(count, sizeof(bool));
    int placed_count = 0;

    placed[placed_count++] = guac_rdp_disp_get_region(primary);
    done[0] = true;

    while (placed_count < count) {

        /* Place monitors in order of their distance from the primary monitor,
         * so that each has the monitors between it and the primary monitor to
         * be placed against. Those without a meaningful position are last. */
        int next = -1;
        long long next_distance = LLONG_MAX;

        for (int i = 1; i < count; i++) {

            if (done[i])
                continue;

            const guac_rdp_disp_monitor* monitor = &monitors[i];
            long long distance = LLONG_MAX;

            if (monitor->requested_left != INT_MIN) {

                /* Position of the center of the monitor, relative to the
                 * top-left corner of the primary monitor */
                int x = monitor->requested_left + monitor->requested_width / 2;
                int y = monitor->requested_top + monitor->requested_height / 2;

                if (x < 0 || x >= primary->requested_width
                        || y < 0 || y >= primary->requested_height) {
                    long long x_distance = x - primary->requested_width / 2;
                    long long y_distance = y - primary->requested_height / 2;
                    distance = x_distance * x_distance + y_distance * y_distance;
                }

            }

            if (next == -1 || distance < next_distance) {
                next = i;
                next_distance = distance;
            }

        }

        guac_rdp_disp_monitor* monitor = &monitors[next];
        int left = monitor->requested_left;
        if (next_distance == LLONG_MAX)
            left = guac_rdp_disp_get_bounds(placed, placed_count).right;

        guac_rdp_disp_place_monitor(monitor, left, monitor->requested_top,
                placed, placed_count);

        placed[placed_count++] = guac_rdp_disp_get_region(monitor);
        done[next] = true;

    }

    guac_mem_free(done);
    guac_mem_free(placed);

}

/**
 * Closes the monitor at the given position, if possible. If the monitor at the
 * given position is at the end of the list and there are other monitors, it
 * will be closed. Do nothing otherwise.
 *
 * @param disp
 *     The display update module to close the monitor of.
 *
 * @param x_position
 *     The position of the monitor to close.
 *
 * @return
 *     true if the monitor was closed, false otherwise.
 */
static bool guac_rdp_disp_close_monitor(guac_rdp_disp* disp, int x_position) {

    int max_position = disp->monitors_count - 1;

    /* Primary monitor or invalid position */
    if (x_position <= 0 || x_position > max_position)
        return false;

    /* The monitor to close is not the last one, so copy memory after it to
     * preserve those positioned after it */
    if (x_position != max_position) {
        int move_count = max_position - x_position;
        memmove(&disp->monitors[x_position],
                &disp->monitors[x_position + 1],
                move_count * sizeof(guac_rdp_disp_monitor));
    }

    /* Deallocate a monitor */
    guac_rdp_disp_realloc_monitors(disp, max_position);
    guac_rdp_disp_arrange_monitors(disp->monitors, disp->monitors_count);
    disp->resize_needed = true;
    disp->windows_changed = true;

    return true;

}

/**
 * Stores the requested size and position of a monitor, adding or removing that
 * monitor if necessary, without sending anything to the RDP server. The
 * parameters are those of guac_rdp_disp_set_size(). The lock of the display
 * update module must be held.
 *
 * @return
 *     true if anything has changed, false otherwise.
 */
static bool guac_rdp_disp_store_size(guac_rdp_disp* disp,
        const guac_rdp_settings* settings, int width, int height,
        int x_position, int top_offset, int left_offset) {

    int min_monitors_requested = x_position + 1;

    /* Add one to account for the primary monitor */
    int max_monitors = settings->max_secondary_monitors + 1;

    /* Ignore invalid requests :
     * - Invalid monitor index.
     * - Too many monitors requested.
     * - Missing intermediate monitor(s).
     */
    if (x_position < 0 || max_monitors < min_monitors_requested
            || disp->monitors_count + 1 < min_monitors_requested)
        return false;

    guac_rect resize = {
        .left = 0,
        .top = 0,
        .right = width,
        .bottom = height
    };

    /* Fit width and height within bounds, maintaining aspect ratio */
    guac_rect_shrink(&resize, GUAC_RDP_DISP_MAX_SIZE, GUAC_RDP_DISP_MAX_SIZE);

    width = guac_rect_width(&resize);
    height = guac_rect_height(&resize);

    if (width > 0 && height > 0) {

        /* As it's possible for a rectangle to exceed the maximum allowed
        * dimensions, yet fall below the minimum allowed dimensions once adjusted,
        * we don't bother preserving aspect ratio for the unlikely case that a
        * dimension is below the minimums (consider a rectangle like 16384x256) */
        if (width  < GUAC_RDP_DISP_MIN_SIZE) width  = GUAC_RDP_DISP_MIN_SIZE;
        if (height < GUAC_RDP_DISP_MIN_SIZE) height = GUAC_RDP_DISP_MIN_SIZE;

        /* Width must be even */
        if (width % 2 == 1)
            width -= 1;

        /* Reallocate monitors if needed */
        bool added = disp->monitors_count < min_monitors_requested;
        if (added) {
            guac_rdp_disp_realloc_monitors(disp, min_monitors_requested);
            disp->windows_changed = true;
        }

        guac_rdp_disp_monitor* monitor = &disp->monitors[x_position];

        /* All offsets are relative to the primary monitor */
        if (x_position == 0) {
            top_offset = 0;
            left_offset = 0;
        }

        /* Store deferred size if changed */
        if (!added && monitor->requested_width == width
                && monitor->requested_height == height
                && monitor->x_position == x_position
                && monitor->requested_top == top_offset
                && monitor->requested_left == left_offset)
            return false;

        monitor->requested_width  = width;
        monitor->requested_height = height;
        monitor->x_position       = x_position;
        monitor->requested_top    = top_offset;
        monitor->requested_left   = left_offset;

        guac_rdp_disp_arrange_monitors(disp->monitors, disp->monitors_count);
        disp->resize_needed = true;

    }

    /* Try to close monitor or ignore request */
    else if (!guac_rdp_disp_close_monitor(disp, x_position))
        return false;

    return true;

}

void guac_rdp_disp_set_size(guac_rdp_disp* disp, guac_rdp_settings* settings,
        freerdp* rdp_inst, int width, int height, int x_position,
        int top_offset, int left_offset) {

    pthread_mutex_lock(&disp->lock);
    bool changed = guac_rdp_disp_store_size(disp, settings, width, height,
            x_position, top_offset, left_offset);
    pthread_mutex_unlock(&disp->lock);

    /* Send display update notification if possible */
    if (changed)
        guac_rdp_disp_update_size(disp, settings, rdp_inst);

}

/**
 * Returns the smallest rectangle containing all of the given monitors.
 *
 * @param monitors
 *     The monitors, which must already have been arranged.
 *
 * @param count
 *     The number of monitors.
 *
 * @return
 *     The smallest rectangle containing all monitors, relative to the primary
 *     monitor.
 */
static guac_rect guac_rdp_disp_get_desktop(const guac_rdp_disp_monitor* monitors,
        int count) {

    guac_rect* regions = guac_mem_alloc(count, sizeof(guac_rect));
    for (int i = 0; i < count; i++)
        regions[i] = guac_rdp_disp_get_region(&monitors[i]);

    guac_rect bounds = guac_rdp_disp_get_bounds(regions, count);
    guac_mem_free(regions);
    return bounds;

}

/**
 * Returns whether a display update should be sent now. The lock of the display
 * update module must be held.
 *
 * @param disp
 *     The display update module to check.
 *
 * @param rdp_inst
 *     The FreeRDP instance associated with the current or pending RDP session,
 *     or NULL if there is none.
 *
 * @return
 *     true if an update should be sent now, false if there is nothing to send
 *     or an update was sent too recently.
 */
static bool guac_rdp_disp_update_due(const guac_rdp_disp* disp,
        const freerdp* rdp_inst) {

    /* Limit display update frequency */
    if (guac_timestamp_current() - disp->last_request <= GUAC_RDP_DISP_UPDATE_INTERVAL)
        return false;

    /* Do NOT send requests unless the size will change */
    return rdp_inst == NULL || disp->resize_needed;

}

/**
 * Sends the monitor layout last sent to the RDP server to all connected
 * clients using the "multimon-layout" parameter of the default layer. If this
 * changes which part of the default layer is held by any browser window, the
 * default layer is sent again in full with the next frame.
 *
 * @param disp
 *     The display update module whose layout should be sent.
 */
static void guac_rdp_disp_publish_layout(guac_rdp_disp* disp);

void guac_rdp_disp_update_size(guac_rdp_disp* disp,
        guac_rdp_settings* settings, freerdp* rdp_inst) {

    guac_rdp_client* rdp_client = (guac_rdp_client*) disp->client->data;

    /* Avoid waiting for message_lock unless there is something to send */
    pthread_mutex_lock(&disp->lock);
    bool due = guac_rdp_disp_update_due(disp, rdp_inst);
    bool connected = settings->resize_method == GUAC_RESIZE_DISPLAY_UPDATE
        && disp->disp != NULL;
    pthread_mutex_unlock(&disp->lock);

    if (!due)
        return;

    if (!connected) {

        pthread_mutex_lock(&disp->lock);

        if (guac_rdp_disp_update_due(disp, rdp_inst)) {

            disp->last_request = guac_timestamp_current();
            disp->resize_needed = false;

            if (settings->resize_method == GUAC_RESIZE_RECONNECT) {

                /* Update settings with new dimensions. The remote desktop will
                 * be the size of the area covered by all monitors. */
                guac_rect desktop = guac_rdp_disp_get_desktop(disp->monitors,
                        disp->monitors_count);
                settings->width = guac_rect_width(&desktop);
                settings->height = guac_rect_height(&desktop);

                /* Signal reconnect */
                disp->reconnect_needed = 1;

            }

        }

        pthread_mutex_unlock(&disp->lock);
        return;

    }

    /* Hold message_lock from before the layout is read until it has been sent,
     * such that the last layout sent is always that within sent_monitors */
    pthread_mutex_lock(&(rdp_client->message_lock));
    pthread_mutex_lock(&disp->lock);

    /* The situation may have changed while waiting for message_lock */
    DispClientContext* channel = disp->disp;
    if (channel == NULL || !guac_rdp_disp_update_due(disp, rdp_inst)) {
        pthread_mutex_unlock(&disp->lock);
        pthread_mutex_unlock(&(rdp_client->message_lock));
        return;
    }

    disp->last_request = guac_timestamp_current();
    disp->resize_needed = false;

    /* Whether windows have been opened or closed is published along with the
     * layout that results */
    bool windows_changed = disp->windows_changed;
    disp->windows_changed = false;

    int monitors_count = disp->monitors_count;
    guac_rdp_disp_monitor* sending = guac_mem_alloc(monitors_count,
            sizeof(guac_rdp_disp_monitor));
    memcpy(sending, disp->monitors,
            guac_mem_ckd_mul_or_die(monitors_count, sizeof(guac_rdp_disp_monitor)));

    /* Init monitors layout */
    DISPLAY_CONTROL_MONITOR_LAYOUT* monitors;
    monitors = guac_mem_alloc(monitors_count, sizeof(DISPLAY_CONTROL_MONITOR_LAYOUT));

    for (int i = 0; i < monitors_count; i++) {

        /* First monitor is the primary */
        int primary_monitor = (i == 0 ? 1 : 0);

        /* Set current monitor properties */
        monitors[i].Flags = primary_monitor;
        monitors[i].Left = sending[i].left_offset;
        monitors[i].Top = sending[i].top_offset;
        monitors[i].Width = sending[i].requested_width;
        monitors[i].Height = sending[i].requested_height;
        monitors[i].Orientation = 0;
        monitors[i].PhysicalWidth = 0;
        monitors[i].PhysicalHeight = 0;
    }

    /* Send display update notification (the lock of the display update module
     * must not be held while sending RDP messages) */
    pthread_mutex_unlock(&disp->lock);
    UINT status = channel->SendMonitorLayout(channel, monitors_count, monitors);
    guac_mem_free(monitors);
    pthread_mutex_lock(&disp->lock);

    /* The RDP server still has the previous layout if nothing was sent */
    if (status != CHANNEL_RC_OK) {

        disp->windows_changed = disp->windows_changed || windows_changed;

        pthread_mutex_unlock(&disp->lock);
        pthread_mutex_unlock(&(rdp_client->message_lock));

        guac_mem_free(sending);
        guac_client_log(disp->client, GUAC_LOG_WARNING, "Display update "
                "could not be sent (error %u).", (unsigned int) status);
        return;

    }

    guac_mem_free(disp->sent_monitors);
    disp->sent_monitors = sending;
    disp->sent_monitors_count = monitors_count;
    disp->sent_windows_changed = disp->sent_windows_changed || windows_changed;

    /* The layout is normally published once the RDP server has resized the
     * desktop. If the desktop already has the size needed, the RDP server may
     * not report anything. This is the case if only the arrangement of the
     * monitors has changed, or if a change was reverted before the RDP server
     * applied it. */
    guac_rect desktop = guac_rdp_disp_get_desktop(sending, monitors_count);
    int width = guac_rect_width(&desktop);
    int height = guac_rect_height(&desktop);

    pthread_mutex_lock(&disp->published_lock);
    guac_rect published = guac_rdp_disp_get_bounds(disp->published_monitors,
            disp->published_monitors_count);
    pthread_mutex_unlock(&disp->published_lock);

    bool same_size = (disp->desktop_width == width && disp->desktop_height == height)
        || (guac_rect_width(&published) == width && guac_rect_height(&published) == height);

    pthread_mutex_unlock(&disp->lock);

    /* Publish before releasing message_lock, such that no newer layout can be
     * sent and the display cannot be freed by a disconnect in the meantime */
    if (same_size)
        guac_rdp_disp_publish_layout(disp);

    pthread_mutex_unlock(&(rdp_client->message_lock));

}

void guac_rdp_disp_channel_closed(guac_rdp_disp* disp) {
    pthread_mutex_lock(&disp->lock);
    disp->disp = NULL;
    pthread_mutex_unlock(&disp->lock);
}

int guac_rdp_disp_reconnect_needed(guac_rdp_disp* disp) {
    guac_rdp_client* rdp_client = (guac_rdp_client*) disp->client->data;

    /* Do not reconnect if files are open. */
    if (rdp_client->filesystem != NULL
            && rdp_client->filesystem->open_files > 0)
        return 0;

    /* Do not reconnect if an active print job is present */
    if (rdp_client->active_job != NULL)
        return 0;

    pthread_mutex_lock(&disp->lock);
    int reconnect_needed = disp->reconnect_needed;
    pthread_mutex_unlock(&disp->lock);

    return reconnect_needed;

}

void guac_rdp_disp_reconnect_complete(guac_rdp_disp* disp) {
    pthread_mutex_lock(&disp->lock);
    disp->reconnect_needed = 0;
    disp->last_request = guac_timestamp_current();
    pthread_mutex_unlock(&disp->lock);
}

bool guac_rdp_disp_set_published_monitors(guac_rdp_disp* disp,
        const guac_rect* monitors, int count) {

    /* The default layer starts at the top of the topmost monitor and the left
     * side of the leftmost monitor, while offsets are relative to the primary
     * monitor and may be negative */
    guac_rect bounds = guac_rdp_disp_get_bounds(monitors, count);

    pthread_mutex_lock(&disp->published_lock);

    guac_rect* previous = disp->published_monitors;
    int previous_count = disp->published_monitors_count;

    /* If a monitor was removed, later monitors have taken the place of those
     * before them, and thus may differ even if their regions do not */
    bool moved = count > 1 && count < previous_count;

    guac_rect* published = guac_mem_alloc(count, sizeof(guac_rect));
    for (int i = 0; i < count; i++) {

        guac_rect_init(&published[i],
                monitors[i].left - bounds.left, monitors[i].top - bounds.top,
                guac_rect_width(&monitors[i]), guac_rect_height(&monitors[i]));

        /* Each window has already been sent whatever was within its region.
         * Anything else may have been part of the default layer for some time,
         * even if outside all previous regions, as the size of the desktop
         * does not necessarily match them while the layout is changing. */
        bool same_region = i < previous_count
            && published[i].left == previous[i].left
            && published[i].top == previous[i].top
            && published[i].right <= previous[i].right
            && published[i].bottom <= previous[i].bottom;

        /* A single window always holds the whole default layer */
        if (!same_region && (count > 1 || previous_count > 1))
            moved = true;

    }

    guac_mem_free(previous);
    disp->published_monitors = published;
    disp->published_monitors_count = count;

    pthread_mutex_unlock(&disp->published_lock);
    return moved;

}

/**
 * The maximum size of the JSON describing the layout of one monitor, in bytes.
 * This is larger than the description of a monitor having the longest possible
 * value for each of its properties.
 */
#define GUAC_RDP_DISP_LAYOUT_JSON_MONITOR_SIZE 128

static void guac_rdp_disp_publish_layout(guac_rdp_disp* disp) {

    guac_client* client = disp->client;
    guac_rdp_client* rdp_client = (guac_rdp_client*) client->data;

    /* Hold the lock until the layout has been sent, such that the last layout
     * received by the client is always that within published_monitors */
    pthread_mutex_lock(&disp->lock);

    /* Changes not yet sent to the RDP server do not affect the desktop. If
     * nothing was ever sent, only the requested monitors are known. */
    const guac_rdp_disp_monitor* monitors = disp->sent_monitors;
    int monitors_count = disp->sent_monitors_count;
    if (monitors == NULL) {
        monitors = disp->monitors;
        monitors_count = disp->monitors_count;
    }

    /* Make json string containing monitor information, with space for the
     * enclosing braces and null terminator */
    size_t json_size = guac_mem_ckd_mul_or_die(monitors_count + 1,
            GUAC_RDP_DISP_LAYOUT_JSON_MONITOR_SIZE);
    char* json = guac_mem_alloc(json_size);
    size_t pos = 0;
    json[pos++] = '{';

    /* The regions being published, for guac_rdp_disp_should_decompose_copy() */
    guac_rect* published = guac_mem_alloc(monitors_count, sizeof(guac_rect));
    int published_count = 0;

    for (int i = 0; i < monitors_count; i++) {

        guac_rdp_disp_monitor monitor = monitors[i];

        /* Skip monitors that have not been initialized yet */
        if (monitor.requested_width == 0 || monitor.requested_height == 0)
            continue;

        /* Append monitor information to JSON string, with a comma between
         * monitors */
        size_t remaining = json_size - pos - 2;
        int length = snprintf(json + pos, remaining,
            "%s\"%d\": {\"left\":%d,\"top\":%d,\"width\":%d,\"height\":%d}",
            published_count > 0 ? "," : "",
            i,
            monitor.left_offset,
            monitor.top_offset,
            monitor.requested_width,
            monitor.requested_height
        );

        /* This cannot happen, as the buffer is sized for the longest possible
         * description of each monitor */
        if (length < 0 || (size_t) length >= remaining) {
            json[pos] = '\0';
            break;
        }

        pos += length;
        published[published_count++] = guac_rdp_disp_get_region(&monitor);

    }

    json[pos++] = '}';
    json[pos] = '\0';

    /* Record the regions before publishing them, so that no copy crossing them
     * is sent once the client may already be cropping by them */
    bool moved = guac_rdp_disp_set_published_monitors(disp, published,
            published_count);
    guac_mem_free(published);

    /* A window opened in place of another has not been sent anything, even if
     * its region is the same. A single window always holds the whole default
     * layer. */
    if (disp->sent_windows_changed && published_count > 1)
        moved = true;

    disp->sent_windows_changed = false;

    /* Send monitor info to the client */
    guac_protocol_send_set(client->socket, GUAC_DEFAULT_LAYER,
            GUAC_PROTOCOL_LAYER_PARAMETER_MULTIMON_LAYOUT, json);
    guac_mem_free(json);

    pthread_mutex_unlock(&disp->lock);

    /* Windows keep whatever they had already drawn when their region changes,
     * and unchanged parts of the desktop are not normally sent again. This
     * must follow the layout, such that it is drawn using that layout. */
    if (moved) {

        guac_display_resend_default_layer(rdp_client->display);
        guac_rdp_gdi_set_modified(rdp_client);

        /* The RDP client thread notifies the render thread of changes. Wake
         * that thread, as it may otherwise wait until the RDP server sends
         * something, and this function is also called by other threads. */
        SetEvent(rdp_client->input_event_queued);

    }

}

void guac_rdp_disp_desktop_resized(guac_rdp_disp* disp, int width, int height) {

    pthread_mutex_lock(&disp->lock);
    disp->desktop_width = width;
    disp->desktop_height = height;
    pthread_mutex_unlock(&disp->lock);

    /* Send the layout that the desktop was resized to fit */
    guac_rdp_disp_publish_layout(disp);

}

/**
 * Returns whether the given region is entirely within the given monitor.
 *
 * @param monitor
 *     The monitor region to test against.
 *
 * @param x
 *     The X coordinate of the region's top-left corner.
 *
 * @param y
 *     The Y coordinate of the region's top-left corner.
 *
 * @param width
 *     The width of the region, in pixels.
 *
 * @param height
 *     The height of the region, in pixels.
 *
 * @return
 *     true if the region is entirely within the monitor, false otherwise.
 */
static bool guac_rdp_disp_monitor_contains(const guac_rect* monitor,
        int x, int y, int width, int height) {
    return x >= monitor->left && x + width  <= monitor->right
        && y >= monitor->top  && y + height <= monitor->bottom;
}

bool guac_rdp_disp_should_decompose_copy(void* closure,
        int src_x, int src_y, int width, int height, int dst_x, int dst_y) {

    guac_rdp_disp* disp = (guac_rdp_disp*) closure;

    /* This is called while libguac holds its own locks, so it must not block.
     * Sending an image is always correct, so do that if the layout is being
     * updated. */
    if (pthread_mutex_trylock(&disp->published_lock) != 0)
        return true;

    /* With a single monitor, the only window holds the whole default layer */
    bool decompose = disp->published_monitors_count > 1;

    /* The copy can stay a copy if any one monitor holds all of it */
    for (int i = 0; i < disp->published_monitors_count && decompose; i++) {
        const guac_rect* monitor = &disp->published_monitors[i];
        if (guac_rdp_disp_monitor_contains(monitor, src_x, src_y, width, height)
                && guac_rdp_disp_monitor_contains(monitor, dst_x, dst_y, width, height))
            decompose = false;
    }

    pthread_mutex_unlock(&disp->published_lock);
    return decompose;

}

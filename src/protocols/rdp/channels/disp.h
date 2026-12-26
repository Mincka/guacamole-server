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

#ifndef GUAC_RDP_CHANNELS_DISP_H
#define GUAC_RDP_CHANNELS_DISP_H

#include "settings.h"

#include <freerdp/client/disp.h>
#include <freerdp/freerdp.h>
#include <guacamole/client.h>
#include <guacamole/rect.h>
#include <guacamole/timestamp.h>

#include <pthread.h>
#include <stdbool.h>

/**
 * The minimum value for width or height, in pixels.
 */
#define GUAC_RDP_DISP_MIN_SIZE 200

/**
 * The maximum value for width or height, in pixels.
 */
#define GUAC_RDP_DISP_MAX_SIZE 8192

/**
 * The minimum amount of time that must elapse between display size updates,
 * in milliseconds.
 */
#define GUAC_RDP_DISP_UPDATE_INTERVAL 500

/**
 * The largest distance between a monitor and the primary monitor that a client
 * may request in any direction, in pixels. This is far larger than any usable
 * layout, and exists only to keep calculations from overflowing.
 */
#define GUAC_RDP_DISP_MAX_OFFSET 65536

/**
 * Monitor properties (size, position).
 */
typedef struct guac_rdp_disp_monitor {

    /**
     * The last requested screen width, in pixels.
     */
    int requested_width;

    /**
     * The last requested screen height, in pixels.
     */
    int requested_height;

    /*
     * The position of the monitor relative to the other monitors.
     */
    int x_position;

    /**
     * The offset of the top of the monitor from the top of the primary
     * monitor as requested by the client, in pixels.
     */
    int requested_top;

    /**
     * The offset of the left side of the monitor from the left side of the
     * primary monitor as requested by the client, in pixels, or INT_MIN if the
     * client did not provide one.
     */
    int requested_left;

    /**
     * The offset of the top of the monitor from the top of the primary
     * monitor, in pixels, as assigned by guac_rdp_disp_arrange_monitors().
     * This is negative if the monitor starts above the primary monitor.
     */
    int top_offset;

    /**
     * The offset of the left side of the monitor from the left side of the
     * primary monitor, in pixels, as assigned by
     * guac_rdp_disp_arrange_monitors(). This is negative if the monitor starts
     * to the left of the primary monitor.
     */
    int left_offset;

} guac_rdp_disp_monitor;

/**
 * Display size update module.
 */
typedef struct guac_rdp_disp {

    /**
     * The guac_client instance handling the relevant RDP connection.
     */
    guac_client* client;

    /**
     * Lock which guards everything else in this structure, except for
     * published_monitors and published_monitors_count, as sizes are requested
     * by the threads of users while the RDP client thread applies them.
     *
     * If the message_lock of the guac_rdp_client is also needed, it MUST be
     * acquired first, as it is usually already held when FreeRDP invokes a
     * callback while handling events. Callbacks must not rely on this, as
     * FreeRDP may also invoke them from its own threads. This lock must
     * therefore not be held while calling any function that sends RDP
     * messages. It also must not be acquired by anything called while
     * guac_display holds its own locks.
     */
    pthread_mutex_t lock;

    /**
     * Display control interface, or NULL if the display update channel is not
     * connected. While this is non-NULL and message_lock is held, the
     * guac_display of the connection exists and is not being freed.
     */
    DispClientContext* disp;

    /**
     * The timestamp of the last display update request, or 0 if no request
     * has been sent yet.
     */
    guac_timestamp last_request;

    /**
     * Monitor properties (size, position). 
     */
    guac_rdp_disp_monitor* monitors;

    /**
     * The number of monitors.
     */
    int monitors_count;

    /**
     * Whether the size has changed and the RDP connection must be closed and
     * reestablished.
     */
    int reconnect_needed;

    /**
     * At least one monitor has been resized or moved and the display must be
     * resized.
     */
    bool resize_needed;

    /**
     * The monitors as they were when last sent to the RDP server. This differs
     * from the monitors array if further changes have been requested since. The
     * RDP server applies only what it has been sent, so this is what must be
     * published to the client. NULL if nothing has been sent.
     */
    guac_rdp_disp_monitor* sent_monitors;

    /**
     * The number of entries in sent_monitors.
     */
    int sent_monitors_count;

    /**
     * Whether any monitor has been added or removed since a layout was last
     * sent to the RDP server.
     */
    bool windows_changed;

    /**
     * Whether any monitor had been added or removed when a layout was sent to
     * the RDP server, where no layout has been published to the client since.
     * A window which has taken the place of another has not been sent the
     * contents of its region, even if that region has not changed.
     */
    bool sent_windows_changed;

    /**
     * The width of the remote desktop as last reported by the RDP server, in
     * pixels, or 0 if the RDP server has not resized the desktop.
     */
    int desktop_width;

    /**
     * The height of the remote desktop as last reported by the RDP server, in
     * pixels, or 0 if the RDP server has not resized the desktop.
     */
    int desktop_height;

    /**
     * The monitor regions last published to the client in the
     * "multimon-layout" parameter, in coordinates of the default layer. Each
     * browser window holds only its own region of the default layer, so these
     * are the regions that a copy within the default layer must not cross.
     * This differs from the monitors array while a requested change has not
     * yet been applied by the RDP server. NULL if nothing has been published.
     * Guarded by published_lock.
     */
    guac_rect* published_monitors;

    /**
     * The number of entries in published_monitors. Guarded by published_lock.
     */
    int published_monitors_count;

    /**
     * Lock which guards published_monitors and published_monitors_count,
     * which are written when a layout is published and read while guac_display
     * flushes a frame. If the other lock of this structure is also needed, it
     * must be acquired first.
     */
    pthread_mutex_t published_lock;

} guac_rdp_disp;

/**
 * Allocates a new display update module, which will ultimately control the
 * display update channel once connected.
 *
 * @param client
 *     The guac_client instance handling the relevant RDP connection.
 *
 * @return
 *     A newly-allocated display update module.
 */
guac_rdp_disp* guac_rdp_disp_alloc(guac_client* client);

/**
 * Frees the resources associated with support for the RDP Display Update
 * channel. Only resources specific to Guacamole are freed. Resources specific
 * to FreeRDP's handling of the Display Update channel will be freed by
 * FreeRDP. If no resources are currently allocated for Display Update support,
 * this function has no effect.
 *
 * @param disp
 *     The display update module to free.
 */
void guac_rdp_disp_free(guac_rdp_disp* disp);

/**
 * Adds FreeRDP's "disp" plugin to the list of dynamic virtual channel plugins
 * to be loaded by FreeRDP's "drdynvc" plugin. The context of the plugin will
 * automatically be associated with the guac_rdp_disp instance pointed to by the
 * current guac_rdp_client. The plugin will only be loaded once the "drdynvc"
 * plugin is loaded. The "disp" plugin ultimately adds support for the Display
 * Update channel.
 *
 * If failures occur, messages noting the specifics of those failures will be
 * logged, and the RDP side of Display Update support will not be functional.
 *
 * This MUST be called within the PreConnect callback of the freerdp instance
 * for Display Update support to be loaded.
 *
 * @param context
 *     The rdpContext associated with the active RDP session.
 */
void guac_rdp_disp_load_plugin(rdpContext* context);

/**
 * Requests a display size update, which may then be sent immediately to the
 * RDP server. If an update was recently sent, this update may be delayed until
 * the RDP server has had time to settle. The width/height values provided may
 * be automatically altered to comply with the restrictions imposed by the
 * display update channel.
 *
 * @param disp
 *     The display update module which should maintain the requested size,
 *     sending the corresponding display update request when appropriate.
 *
 * @param settings
 *     The RDP client settings associated with the current or pending RDP
 *     session. These settings will be automatically adjusted to match the new
 *     screen size.
 *
 * @param rdp_inst
 *     The FreeRDP instance associated with the current or pending RDP session,
 *     if any. If no RDP session is active, this should be NULL.
 *
 * @param width
 *     The desired display width, in pixels. Due to the restrictions of the RDP
 *     display update channel, this will be constrained to the range of 200
 *     through 8192 inclusive, and rounded down to the nearest even number.
 *
 * @param height
 *     The desired display height, in pixels. Due to the restrictions of the
 *     RDP display update channel, this will be constrained to the range of 200
 *     through 8192 inclusive.
 * 
 * @param x_position
 *    The position of the monitor to resize, relative to other monitors.
 *
 * @param top_offset
 *   The offset of the monitor from the top of the primary monitor, in pixels.
 *
 * @param left_offset
 *   The offset of the monitor from the left side of the primary monitor, in
 *   pixels, or INT_MIN if not known. If not known, the preferred position of
 *   the monitor is to the right of all monitors having known positions, at the
 *   given top offset. As with any monitor, it is placed at the closest
 *   position acceptable to the RDP server, which may differ.
 */
void guac_rdp_disp_set_size(guac_rdp_disp* disp, guac_rdp_settings* settings,
        freerdp* rdp_inst, int width, int height, int x_position,
        int top_offset, int left_offset);

/**
 * Converts an offset between monitors from client pixels to remote pixels,
 * limiting both the given offset and the result to GUAC_RDP_DISP_MAX_OFFSET in
 * either direction. If either resolution is not positive, the offset is not
 * converted.
 *
 * @param offset
 *     The offset to convert, in client pixels.
 *
 * @param resolution
 *     The resolution of the remote display, in DPI.
 *
 * @param optimal_resolution
 *     The resolution of the client display, in DPI.
 *
 * @return
 *     The equivalent offset in remote pixels.
 */
int guac_rdp_disp_scale_offset(int offset, int resolution,
        int optimal_resolution);

/**
 * Assigns the top_offset and left_offset of each of the given monitors, such
 * that the arrangement is as close as possible to that requested by the client
 * while being acceptable to the RDP server: the primary monitor is at (0, 0),
 * no monitors overlap, and each monitor touches another.
 *
 * The positions requested by clients cannot be used as they are. They are the
 * positions of browser windows, which typically have space between them (the
 * borders and toolbars of those windows) or overlap. A monitor whose window is
 * mostly in front of the primary monitor's window has no meaningful position,
 * nor has a monitor whose left offset is not known. The preferred position of
 * such a monitor is to the right of all monitors that have already been
 * placed, at its requested top offset. Every monitor is placed at the
 * acceptable position closest to its preferred position, which is not
 * necessarily in the same direction: a monitor requested far below the bottom
 * of its neighbors may be placed below them rather than beside them.
 *
 * @param monitors
 *     The monitors to arrange. The first is the primary monitor.
 *
 * @param count
 *     The number of monitors.
 */
void guac_rdp_disp_arrange_monitors(guac_rdp_disp_monitor* monitors, int count);

/**
 * Signals the given display update module that the RDP server has resized the
 * remote desktop. The monitor layout last sent to the RDP server is sent to all
 * connected clients using the "multimon-layout" parameter of the default layer.
 * If this changes which part of the default layer is held by any browser
 * window, the default layer is sent again in full with the next frame.
 *
 * @param disp
 *     The display update module to signal.
 *
 * @param width
 *     The new width of the remote desktop, in pixels.
 *
 * @param height
 *     The new height of the remote desktop, in pixels.
 */
void guac_rdp_disp_desktop_resized(guac_rdp_disp* disp, int width, int height);

/**
 * Sends an actual display update request to the RDP server based on previous
 * calls to guac_rdp_disp_set_size(). If an update was recently sent, the
 * update may be delayed until a future call to this function. If the RDP
 * session has not yet been established, the request will be delayed until the
 * session exists.
 *
 * @param disp
 *     The display update module which should track the update request.
 *
 * @param settings
 *     The RDP client settings associated with the current or pending RDP
 *     session. These settings will be automatically adjusted to match the new
 *     screen size.
 *
 * @param rdp_inst
 *     The FreeRDP instance associated with the current or pending RDP session,
 *     if any. If no RDP session is active, this should be NULL.
 */
void guac_rdp_disp_update_size(guac_rdp_disp* disp,
        guac_rdp_settings* settings, freerdp* rdp_inst);

/**
 * Signals the given display update module that the display update channel can
 * no longer be used, regardless of whether FreeRDP has reported that it was
 * disconnected. This MUST be called while holding message_lock, after
 * disconnecting from the RDP server and before the guac_display of the
 * connection is freed.
 *
 * @param disp
 *     The display update module to signal.
 */
void guac_rdp_disp_channel_closed(guac_rdp_disp* disp);

/**
 * Signals the given display update module that the requested reconnect has
 * been performed.
 *
 * @param disp
 *     The display update module that should be signaled regarding the state
 *     of reconnection.
 */
void guac_rdp_disp_reconnect_complete(guac_rdp_disp* disp);

/**
 * Returns whether a full RDP reconnect is required for display update changes
 * to take effect.
 *
 * @param disp
 *     The display update module that should be checked to determine whether a
 *     reconnect is required.
 *
 * @return
 *     Non-zero if a reconnect is needed, zero otherwise.
 */
int guac_rdp_disp_reconnect_needed(guac_rdp_disp* disp);

/**
 * Records the monitor regions which are about to be published to the client
 * in the "multimon-layout" parameter, for later use by
 * guac_rdp_disp_should_decompose_copy(). As the client does, the regions are
 * shifted such that the topmost and leftmost monitors are at the top and left
 * edges of the default layer.
 *
 * @param disp
 *     The display update module to update.
 *
 * @param monitors
 *     The regions being published.
 *
 * @param count
 *     The number of regions being published.
 *
 * @return
 *     true if any browser window may now hold a part of the default layer that
 *     it was not previously sent, such that the default layer must be sent
 *     again, false otherwise.
 */
bool guac_rdp_disp_set_published_monitors(guac_rdp_disp* disp,
        const guac_rect* monitors, int count);

/**
 * Decides whether a copy within the default layer must be sent as an image
 * instead, because its source and destination are not both within a single one
 * of the monitor regions last published to the client. Each browser window
 * holds only its own monitor's region of the default layer, so it cannot copy
 * pixels from another monitor's region. Registered with
 * guac_display_set_should_decompose_copy_handler() and called while
 * guac_display flushes a frame; see
 * guac_display_should_decompose_copy_handler.
 *
 * @param closure
 *     The guac_rdp_disp of the connection.
 *
 * @param src_x
 *     The X coordinate of the source region's top-left corner.
 *
 * @param src_y
 *     The Y coordinate of the source region's top-left corner.
 *
 * @param width
 *     The width of the copied region, in pixels.
 *
 * @param height
 *     The height of the copied region, in pixels.
 *
 * @param dst_x
 *     The X coordinate of the destination region's top-left corner.
 *
 * @param dst_y
 *     The Y coordinate of the destination region's top-left corner.
 *
 * @return
 *     true if the copy must be sent as an image, false if it can be sent as a
 *     copy.
 */
bool guac_rdp_disp_should_decompose_copy(void* closure,
        int src_x, int src_y, int width, int height, int dst_x, int dst_y);

#endif


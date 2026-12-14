/*
 * video_renderer.c — AirMirror mirror-mode video renderer.
 *
 * Fresh implementation for the AirMirror project: a GStreamer pipeline
 *  appsrc -> {h264,h265}parse -> decoder -> converter -> videosink
 * fed from the AirPlay mirror RTP thread, embedded into an NSView via
 * GstVideoOverlay. Only the bridge's mirror-mode feature set is
 * implemented (no HLS, jpeg cover art or X11 paths).
 *
 * Timing model: the caller converts the sender's NTP timestamps to our
 * realtime clock (nanoseconds). With sync enabled each buffer carries a
 * PTS relative to the pipeline base time so the sink presents frames in
 * step with the audio sink on the same clock; frames predating the base
 * time are rejected and reported back (they break the decode chain).
 */
#include <gst/gst.h>
#include <gst/app/gstappsrc.h>
#include <gst/video/videooverlay.h>
#include <gst/video/video.h>
#include <stdio.h>
#include <string.h>
#include <stdatomic.h>

#include "video_renderer.h"

#define NSECS_PER_SEC 1000000000ULL

/* codec slots */
enum { CODEC_H264 = 0, CODEC_H265 = 1, NCODECS = 2 };
static const char *codec_names[NCODECS] = { "h264", "h265" };
static const char codec_caps_h264[] =
    "video/x-h264,stream-format=(string)byte-stream,alignment=(string)au";
static const char codec_caps_h265[] =
    "video/x-h265,stream-format=(string)byte-stream,alignment=(string)au";

struct video_renderer_s {
    GstElement *pipeline;
    GstElement *appsrc;
    GstElement *sink;
    GstBus *bus;
    int id;
};

static logger_t *logger = NULL;

static video_renderer_t *slot[NCODECS] = { NULL, NULL };
static int codec_h265_slot = -1;     /* -1 = h265 pipeline not built */
static video_renderer_t *renderer = NULL;

static GstClockTime pipeline_base_time = GST_CLOCK_TIME_NONE;
static bool sync_enabled = false;
static bool awaiting_first_packet = false;
/* Latched by the bus watch and consumed by the host recovery loop. */
static bool pipeline_failed = false;

/* host callbacks */
static video_caps_callback_t caps_cb = NULL;
static void *caps_cb_ctx = NULL;
static video_first_frame_callback_t first_frame_cb = NULL;
static void *first_frame_cb_ctx = NULL;

/* NSView* handed to the sink when it asks for a window handle */
static uintptr_t window_handle = 0;

/* ------------------------------------------------------------------ probes */

/* one-shot: first buffer hitting the sink (lets the host unmask a cover
 * that hides the sink's initial blank/green frame) */
static GstPadProbeReturn
first_buffer_probe(GstPad *pad, GstPadProbeInfo *info, gpointer user_data) {
    (void) pad; (void) user_data;
    if (GST_PAD_PROBE_INFO_TYPE(info) & GST_PAD_PROBE_TYPE_BUFFER) {
        if (first_frame_cb) first_frame_cb(first_frame_cb_ctx);
        return GST_PAD_PROBE_REMOVE;
    }
    return GST_PAD_PROBE_OK;
}

/* report negotiated sink caps (frame size + zero-copy memory type) */
static GstPadProbeReturn
caps_event_probe(GstPad *pad, GstPadProbeInfo *info, gpointer user_data) {
    (void) pad; (void) user_data;
    GstEvent *event = GST_PAD_PROBE_INFO_EVENT(info);
    if (GST_EVENT_TYPE(event) != GST_EVENT_CAPS) return GST_PAD_PROBE_OK;
    GstCaps *caps = NULL;
    gst_event_parse_caps(event, &caps);
    if (!caps || !gst_caps_is_fixed(caps)) return GST_PAD_PROBE_OK;
    char *desc = gst_caps_to_string(caps);
    logger_log(logger, LOGGER_INFO, "video sink caps: %s", desc);
    g_free(desc);
    const GstStructure *s = gst_caps_get_structure(caps, 0);
    int w = 0, h = 0;
    gst_structure_get_int(s, "width", &w);
    gst_structure_get_int(s, "height", &h);
    if (w > 0 && h > 0 && caps_cb) caps_cb(w, h, caps_cb_ctx);
    return GST_PAD_PROBE_OK;
}

/* sink-side fps / presentation-lateness statistics, logged every 5 s */
static _Atomic unsigned long long total_dec_frames = 0;
static _Atomic unsigned long long total_sink_frames = 0;
static guint64 sink_frames = 0;
static gint64  sink_window_start = 0;
static gint64  sink_late_sum = 0;
static gint64  sink_late_max = 0;

static GstPadProbeReturn
sink_stats_probe(GstPad *pad, GstPadProbeInfo *info, gpointer user_data) {
    (void) user_data;
    if (!(GST_PAD_PROBE_INFO_TYPE(info) & GST_PAD_PROBE_TYPE_BUFFER))
        return GST_PAD_PROBE_OK;
    sink_frames++;
    atomic_fetch_add_explicit(&total_sink_frames, 1, memory_order_relaxed);
    GstBuffer *buf = GST_PAD_PROBE_INFO_BUFFER(info);
    GstClockTime pts = GST_BUFFER_PTS(buf);
    if (GST_CLOCK_TIME_IS_VALID(pts)) {
        GstElement *sink = gst_pad_get_parent_element(pad);
        GstClock *clock = sink ? gst_element_get_clock(sink) : NULL;
        if (clock) {
            GstClockTime now = gst_clock_get_time(clock);
            GstClockTime base = gst_element_get_base_time(sink);
            gst_object_unref(clock);
            if (GST_CLOCK_TIME_IS_VALID(now) && GST_CLOCK_TIME_IS_VALID(base) && now >= base) {
                gint64 late = (gint64) ((gint64) (now - base) - (gint64) pts);
                sink_late_sum += late;
                if (late > sink_late_max) sink_late_max = late;
            }
        }
        if (sink) gst_object_unref(sink);
    }
    gint64 now = g_get_monotonic_time();
    if (!sink_window_start) {
        sink_window_start = now;
    } else if (now - sink_window_start >= 5 * G_TIME_SPAN_SECOND) {
        logger_log(logger, LOGGER_INFO,
                   "video sink: rendered %.1f fps over last 5s, lateness avg %.1f ms max %.1f ms",
                   (double) sink_frames * G_TIME_SPAN_SECOND / (double) (now - sink_window_start),
                   sink_frames ? (double) sink_late_sum / (double) sink_frames / 1e6 : 0.0,
                   (double) sink_late_max / 1e6);
        sink_frames = 0;
        sink_window_start = now;
        sink_late_sum = 0;
        sink_late_max = 0;
    }
    return GST_PAD_PROBE_OK;
}

/* decoder-output fps statistics, logged every 5 s */
static guint64 dec_frames = 0;
static gint64  dec_window_start = 0;

static GstPadProbeReturn
decoder_stats_probe(GstPad *pad, GstPadProbeInfo *info, gpointer user_data) {
    (void) pad; (void) user_data;
    if (!(GST_PAD_PROBE_INFO_TYPE(info) & GST_PAD_PROBE_TYPE_BUFFER))
        return GST_PAD_PROBE_OK;
    dec_frames++;
    atomic_fetch_add_explicit(&total_dec_frames, 1, memory_order_relaxed);
    gint64 now = g_get_monotonic_time();
    if (!dec_window_start) {
        dec_window_start = now;
    } else if (now - dec_window_start >= 5 * G_TIME_SPAN_SECOND) {
        logger_log(logger, LOGGER_INFO, "decoder out: %.1f fps over 5s",
                   (double) dec_frames * G_TIME_SPAN_SECOND / (double) (now - dec_window_start));
        dec_frames = 0;
        dec_window_start = now;
    }
    return GST_PAD_PROBE_OK;
}

/* appsrc-side statistics: how late frames arrive vs their deadline */
static guint64 push_frames = 0;
static gint64  push_window_start = 0;
static gint64  push_late_sum = 0;
static gint64  push_late_max = 0;

static void push_stats_tick(uint64_t pts_epoch_ns) {
    push_frames++;
    gint64 late = pts_epoch_ns
        ? (gint64) g_get_real_time() * 1000 - (gint64) pts_epoch_ns : 0;
    push_late_sum += late;
    if (late > push_late_max) push_late_max = late;
    gint64 now = g_get_monotonic_time();
    if (!push_window_start) {
        push_window_start = now;
    } else if (now - push_window_start >= 5 * G_TIME_SPAN_SECOND) {
        logger_log(logger, LOGGER_INFO,
                   "video push: %.1f fps into pipeline over 5s, arrival lateness avg %.1f ms max %.1f ms",
                   (double) push_frames * G_TIME_SPAN_SECOND / (double) (now - push_window_start),
                   push_frames ? (double) push_late_sum / (double) push_frames / 1e6 : 0.0,
                   (double) push_late_max / 1e6);
        push_frames = 0;
        push_window_start = now;
        push_late_sum = 0;
        push_late_max = 0;
    }
}

/* ------------------------------------------------- window-handle embedding */

static GstBusSyncReply
window_handle_sync_handler(GstBus *bus, GstMessage *message, gpointer user_data) {
    (void) bus; (void) user_data;
    if (gst_is_video_overlay_prepare_window_handle_message(message)) {
        if (window_handle) {
            GstElement *sink = GST_ELEMENT(GST_MESSAGE_SRC(message));
            gst_video_overlay_set_window_handle(GST_VIDEO_OVERLAY(sink),
                                                (guintptr) window_handle);
        }
        gst_message_unref(message);
        return GST_BUS_DROP;
    }
    return GST_BUS_PASS;
}

/* ------------------------------------------------------------- bus watch */

static gboolean
pipeline_bus_callback(GstBus *bus, GstMessage *message, void *loop) {
    switch (GST_MESSAGE_TYPE(message)) {
    case GST_MESSAGE_ERROR: {
        GError *err = NULL;
        gchar *debug = NULL;
        pipeline_failed = true;
        gst_message_parse_error(message, &err, &debug);
        logger_log(logger, LOGGER_ERR, "GStreamer error (video): %s %s",
                   GST_MESSAGE_SRC_NAME(message), err->message);
        g_error_free(err);
        g_free(debug);
        if (renderer && renderer->appsrc) {
            gst_app_src_end_of_stream(GST_APP_SRC(renderer->appsrc));
        }
        gst_bus_set_flushing(bus, TRUE);
        if (renderer) gst_element_set_state(renderer->pipeline, GST_STATE_READY);
        g_main_loop_quit((GMainLoop *) loop);
        break;
    }
    case GST_MESSAGE_EOS:
        logger_log(logger, LOGGER_INFO, "GStreamer: End-Of-Stream (video)");
        break;
    case GST_MESSAGE_QOS: {
        /* frame drops at the sink, throttled to one log line per 5 s */
        static guint64 qos_last_dropped = 0;
        static gint64  qos_last_log = 0;
        GstFormat fmt;
        guint64 processed = 0, dropped = 0;
        gst_message_parse_qos_stats(message, &fmt, &processed, &dropped);
        gint64 now = g_get_monotonic_time();
        if (dropped > qos_last_dropped && now - qos_last_log >= 5 * G_TIME_SPAN_SECOND) {
            logger_log(logger, LOGGER_INFO,
                       "video QoS: sink dropped %llu frames in total (+%llu since), processed %llu",
                       (unsigned long long) dropped,
                       (unsigned long long) (dropped - qos_last_dropped),
                       (unsigned long long) processed);
            qos_last_log = now;
        }
        qos_last_dropped = dropped;
        break;
    }
    default:
        break;
    }
    return TRUE;
}

bool video_renderer_take_error(void) {
    bool failed = pipeline_failed;
    pipeline_failed = false;
    return failed;
}

/* ---------------------------------------------------------- construction */

/* videoflip element for a (transform, rotation) pair, or nothing */
static void append_videoflip(GString *launch, videoflip_t transform, videoflip_t rotation) {
    const char *dir = NULL;
    switch (transform) {
    case INVERT:
        switch (rotation) {
        case LEFT:  dir = "GST_VIDEO_ORIENTATION_90R";  break;
        case RIGHT: dir = "GST_VIDEO_ORIENTATION_90L";  break;
        default:    dir = "GST_VIDEO_ORIENTATION_180";  break;
        }
        break;
    case HFLIP:
        switch (rotation) {
        case LEFT:  dir = "GST_VIDEO_ORIENTATION_UL_LR"; break;
        case RIGHT: dir = "GST_VIDEO_ORIENTATION_UR_LL"; break;
        default:    dir = "GST_VIDEO_ORIENTATION_HORIZ"; break;
        }
        break;
    case VFLIP:
        switch (rotation) {
        case LEFT:  dir = "GST_VIDEO_ORIENTATION_UR_LL"; break;
        case RIGHT: dir = "GST_VIDEO_ORIENTATION_UL_LR"; break;
        default:    dir = "GST_VIDEO_ORIENTATION_VERT";  break;
        }
        break;
    default:
        switch (rotation) {
        case LEFT:  dir = "GST_VIDEO_ORIENTATION_90L";  break;
        case RIGHT: dir = "GST_VIDEO_ORIENTATION_90R";  break;
        default:    break;
        }
        break;
    }
    if (dir) {
        g_string_append(launch, "videoflip video-direction=");
        g_string_append(launch, dir);
        g_string_append(launch, " ! ");
    }
}

/* swap every occurrence of one codec's four-letter name for the other's,
 * so h264-oriented element strings ("h264parse", "avdec_h264 ...") become
 * valid for the h265 pipeline */
static void swap_codec_name(GString *launch, const char *from, const char *to) {
    char *pos = launch->str;
    while ((pos = strstr(pos, from))) {
        memcpy(pos, to, 4);
        pos += 4;
    }
}

static void attach_probes(video_renderer_t *r, const char *sink_name) {
    GstElement *sink_el = gst_bin_get_by_name(GST_BIN(r->pipeline), sink_name);
    if (sink_el) {
        GstPad *sink_pad = gst_element_get_static_pad(sink_el, "sink");
        if (sink_pad) {
            gst_pad_add_probe(sink_pad, GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM,
                              caps_event_probe, NULL, NULL);
            gst_pad_add_probe(sink_pad, GST_PAD_PROBE_TYPE_BUFFER,
                              first_buffer_probe, NULL, NULL);
            gst_pad_add_probe(sink_pad, GST_PAD_PROBE_TYPE_BUFFER,
                              sink_stats_probe, NULL, NULL);
            gst_object_unref(sink_pad);
        }
        gst_object_unref(sink_el);
    }
    /* fps probe on the decoder's output pad */
    GstIterator *it = gst_bin_iterate_elements(GST_BIN(r->pipeline));
    GValue item = G_VALUE_INIT;
    while (gst_iterator_next(it, &item) == GST_ITERATOR_OK) {
        GstElement *el = GST_ELEMENT(g_value_get_object(&item));
        GstElementFactory *f = gst_element_get_factory(el);
        const char *fname = f ? gst_plugin_feature_get_name(GST_PLUGIN_FEATURE(f)) : "";
        if (!strncmp(fname, "vtdec", 5) || !strncmp(fname, "avdec", 5)) {
            GstPad *src_pad = gst_element_get_static_pad(el, "src");
            if (src_pad) {
                gst_pad_add_probe(src_pad, GST_PAD_PROBE_TYPE_BUFFER,
                                  decoder_stats_probe, NULL, NULL);
                gst_object_unref(src_pad);
            }
        }
        g_value_reset(&item);
    }
    gst_iterator_free(it);
}

void video_renderer_init(logger_t *render_logger, const char *server_name,
                         videoflip_t videoflip[2], const char *parser,
                         const char *rtp_pipeline, const char *decoder,
                         const char *converter, const char *videosink,
                         const char *videosink_options,
                         bool initial_fullscreen, bool video_sync,
                         bool h265_support, bool coverart_support,
                         guint playbin_version, const char *uri) {
    (void) server_name; (void) rtp_pipeline; (void) initial_fullscreen;
    (void) coverart_support; (void) playbin_version; (void) uri;

    logger = render_logger;
    sync_enabled = video_sync;
    pipeline_failed = false;
    codec_h265_slot = h265_support ? CODEC_H265 : -1;
    int n = h265_support ? NCODECS : 1;

    GstClock *clock = gst_system_clock_obtain();
    g_object_set(clock, "clock-type", GST_CLOCK_TYPE_REALTIME, NULL);

    for (int i = 0; i < n; i++) {
        slot[i] = calloc(1, sizeof(video_renderer_t));
        slot[i]->id = i;

        GString *launch = g_string_new("appsrc name=video_source ! queue ! ");
        g_string_append(launch, parser);
        g_string_append(launch, " ! ");
        g_string_append(launch, decoder);
        g_string_append(launch, " ! ");
        append_videoflip(launch, videoflip[0], videoflip[1]);
        if (strlen(converter)) {
            g_string_append(launch, converter);
            g_string_append(launch, " ! ");
            /* GPU converters (glcolorconvert, GLMemory zero-copy from vtdec)
             * must not be followed by a system-memory videoscale, which
             * would force a frame download */
            if (strncmp(converter, "gl", 2)) {
                g_string_append(launch, "videoscale ! ");
            }
        }
        g_string_append(launch, videosink);
        g_string_append(launch, " name=");
        g_string_append(launch, videosink);
        g_string_append(launch, "_");
        g_string_append(launch, codec_names[i]);
        g_string_append(launch, videosink_options);
        g_string_append(launch, video_sync ? " sync=true" : " sync=false");

        if (i == CODEC_H265) {
            swap_codec_name(launch, codec_names[CODEC_H264], codec_names[CODEC_H265]);
        }

        logger_log(logger, LOGGER_DEBUG, "GStreamer video pipeline %d:\n\"%s\"",
                   i + 1, launch->str);
        GError *error = NULL;
        slot[i]->pipeline = gst_parse_launch(launch->str, &error);
        if (error) {
            logger_log(logger, LOGGER_ERR,
                       "gst_parse_launch failed for video pipeline %d: %s\nlaunch was [%s]",
                       i + 1, error->message, launch->str);
            g_clear_error(&error);
        }
        g_string_free(launch, TRUE);
        if (!slot[i]->pipeline) {
            /* keep the slot NULL on failure: every consumer treats a NULL
             * slot as "no pipeline" and degrades cleanly */
            free(slot[i]);
            slot[i] = NULL;
            continue;
        }

        gst_pipeline_use_clock(GST_PIPELINE_CAST(slot[i]->pipeline), clock);
        slot[i]->appsrc = gst_bin_get_by_name(GST_BIN(slot[i]->pipeline), "video_source");
        GstCaps *caps = gst_caps_from_string(i == CODEC_H265 ? codec_caps_h265
                                                             : codec_caps_h264);
        g_object_set(slot[i]->appsrc, "caps", caps, "stream-type", 0,
                     "is-live", TRUE, "format", GST_FORMAT_TIME, NULL);
        gst_caps_unref(caps);

        char sink_name[96];
        snprintf(sink_name, sizeof(sink_name), "%s_%s", videosink, codec_names[i]);
        slot[i]->sink = gst_bin_get_by_name(GST_BIN(slot[i]->pipeline), sink_name);
        if (slot[i]->sink) {
            /* BaseSink retains only a reference to the latest sample. This lets
             * the bridge preserve the last picture across a renderer rebuild
             * without copying every frame. */
            g_object_set(slot[i]->sink, "enable-last-sample", TRUE, NULL);
        }
        attach_probes(slot[i], sink_name);

        slot[i]->bus = gst_element_get_bus(slot[i]->pipeline);
        gst_bus_set_sync_handler(slot[i]->bus, window_handle_sync_handler, NULL, NULL);

        gst_element_set_state(slot[i]->pipeline, GST_STATE_READY);
        GstState state;
        if (gst_element_get_state(slot[i]->pipeline, &state, NULL,
                                  100 * GST_MSECOND) != GST_STATE_CHANGE_SUCCESS) {
            logger_log(logger, LOGGER_ERR, "video pipeline %d failed to reach READY", i + 1);
        }
    }
    gst_object_unref(clock);
}

/* -------------------------------------------------------------- teardown */

static void destroy_instance(video_renderer_t *r) {
    if (!r) return;
    GstState state;
    gst_element_get_state(r->pipeline, &state, NULL, 100 * GST_MSECOND);
    if (state != GST_STATE_NULL) {
        if (r->appsrc) gst_app_src_end_of_stream(GST_APP_SRC(r->appsrc));
        gst_element_set_state(r->pipeline, GST_STATE_NULL);
        gst_element_get_state(r->pipeline, &state, NULL, 1000 * GST_MSECOND);
    }
    if (r->appsrc) gst_object_unref(r->appsrc);
    if (r->sink) gst_object_unref(r->sink);
    if (r->bus) gst_object_unref(r->bus);
    gst_object_unref(r->pipeline);
    free(r);
}

void video_renderer_destroy(void) {
    for (int i = 0; i < NCODECS; i++) {
        destroy_instance(slot[i]);
        slot[i] = NULL;
    }
    renderer = NULL;
}

void video_renderer_stop(void) {
    if (!renderer) return;
    if (renderer->appsrc) gst_app_src_end_of_stream(GST_APP_SRC(renderer->appsrc));
    gst_element_set_state(renderer->pipeline, GST_STATE_NULL);
}

/* ---------------------------------------------------------- state control */

void video_renderer_start(void) {
    /* pipelines idle until the codec is chosen in
     * video_renderer_choose_codec_and_size */
    renderer = NULL;
    awaiting_first_packet = true;
}

void video_renderer_pause(void) {
    if (!renderer) return;
    gst_element_set_state(renderer->pipeline, GST_STATE_PAUSED);
}

void video_renderer_resume(void) {
    if (!renderer) return;
    gst_element_set_state(renderer->pipeline, GST_STATE_PLAYING);
    GstState state;
    gst_element_get_state(renderer->pipeline, &state, NULL, 100 * GST_MSECOND);
    if (renderer->appsrc) {
        pipeline_base_time = gst_element_get_base_time(renderer->appsrc);
    }
}

void video_renderer_flush(void) {
}

int video_renderer_choose_codec_and_size(bool video_is_jpeg, bool video_is_h265,
                                         video_geometry_t *video_geometry) {
    if (video_is_jpeg) return -1;
    logger_log(logger, LOGGER_INFO,
               "*** codec is %s: geometry is (w,h)=(%d,%d) (source); (x,y)=(%d,%d); (w,h)=(%d,%d)",
               video_is_h265 ? "h265" : "h264",
               video_geometry->width_source, video_geometry->height_source,
               video_geometry->x_offset, video_geometry->y_offset,
               video_geometry->width, video_geometry->height);

    int pick = video_is_h265 ? codec_h265_slot : CODEC_H264;
    if (pick < 0 || !slot[pick]) {
        logger_log(logger, LOGGER_ERR, "requested codec %s has no pipeline",
                   video_is_h265 ? "h265" : "h264");
        return -1;
    }
    if (slot[pick] == renderer) return 0;
    if (renderer) return -1;
    renderer = slot[pick];

    gst_element_set_state(renderer->pipeline, GST_STATE_PAUSED);
    GstState state;
    gst_element_get_state(renderer->pipeline, &state, NULL, 1000 * GST_MSECOND);
    gst_element_set_state(renderer->pipeline, GST_STATE_PLAYING);
    GstState old_state, new_state;
    if (gst_element_get_state(renderer->pipeline, &old_state, &new_state,
                              100 * GST_MSECOND) == GST_STATE_CHANGE_FAILURE) {
        logger_log(logger, LOGGER_ERR, "video pipeline failed to reach PLAYING");
        /* leave renderer cleared so a later codec selection can retry and
         * frames are not pushed into a broken pipeline */
        renderer = NULL;
        return -1;
    }
    logger_log(logger, LOGGER_DEBUG, "video pipeline state %s -> %s",
               gst_element_state_get_name(old_state),
               gst_element_state_get_name(new_state));
    pipeline_base_time = gst_element_get_base_time(renderer->appsrc);

    /* the unused codec pipeline is no longer needed */
    for (int i = 0; i < NCODECS; i++) {
        if (slot[i] && slot[i] != renderer) {
            destroy_instance(slot[i]);
            slot[i] = NULL;
        }
    }
    return 0;
}

/* ------------------------------------------------------------ frame input */

static uint64_t push_buffer(unsigned char *data, int *data_len,
                            GstClockTime *pts, uint64_t tick_ns) {
    if (!renderer || !renderer->appsrc) return 0;
    GstBuffer *buffer = gst_buffer_new_allocate(NULL, *data_len, NULL);
    if (pts) GST_BUFFER_PTS(buffer) = *pts;
    gst_buffer_fill(buffer, 0, data, *data_len);
    GstFlowReturn flow = gst_app_src_push_buffer(GST_APP_SRC(renderer->appsrc), buffer);
    if (flow != GST_FLOW_OK) {
        logger_log(logger, LOGGER_WARNING, "video appsrc rejected buffer: %s",
                   gst_flow_get_name(flow));
        /* FLUSHING is expected while a pipeline is being paused/replaced and
         * its own lifecycle path owns recovery. Terminal flow failures must
         * reach the bus watch so the host rebuilds instead of silently freezing. */
        if (flow != GST_FLOW_FLUSHING && renderer->pipeline) {
            GST_ELEMENT_ERROR(renderer->pipeline, STREAM, FAILED,
                              ("video appsrc push failed: %s", gst_flow_get_name(flow)),
                              (NULL));
        }
    }
    push_stats_tick(tick_ns);
    return 0;
}

uint64_t video_renderer_render_buffer(unsigned char *data, int *data_len,
                                      int *nal_count, uint64_t *ntp_time) {
    (void) nal_count;
    if (!data_len || *data_len <= 0) return 0;
    GstClockTime pts = (GstClockTime) *ntp_time;
    if (sync_enabled) {
        if (pts < pipeline_base_time) {
            logger_log(logger, LOGGER_DEBUG,
                       "*** ntp_time %.6f predates pipeline base time %.6f",
                       (double) *ntp_time / NSECS_PER_SEC,
                       (double) pipeline_base_time / NSECS_PER_SEC);
            return (uint64_t) (pipeline_base_time - pts);
        }
        pts -= pipeline_base_time;
    }
    /* annex-B data starts with 0x00 00 00 01; a nonzero first byte means
     * decryption failed upstream */
    if (data[0]) {
        logger_log(logger, LOGGER_ERR, "*** ERROR decryption of video packet failed");
        return 0;
    }
    if (awaiting_first_packet) {
        logger_log(logger, LOGGER_INFO, "Begin streaming to GStreamer video pipeline");
        awaiting_first_packet = false;
    }
    return push_buffer(data, data_len, sync_enabled ? &pts : NULL, *ntp_time);
}

uint64_t video_renderer_render_buffer_replay(unsigned char *data, int *data_len,
                                             int *nal_count, uint64_t *ntp_time) {
    (void) nal_count; (void) ntp_time;
    /* replayed frames predate the new pipeline's base time, so they are
     * pushed untimestamped: the sink presents them as fast as they decode,
     * the reference chain survives, and live frames keep their sync */
    if (!data_len || *data_len <= 0 || data[0]) return 0;
    return push_buffer(data, data_len, NULL, 0);
}

/* Copy the most recently presented frame as tightly packed RGBA pixels.
 * Called only on renderer rebuild, so the conversion cost is off the normal
 * per-frame path. The caller owns the returned malloc'd buffer. */
unsigned char *video_renderer_copy_last_frame_rgba(int *width, int *height) {
    if (!renderer || !renderer->sink || !width || !height) return NULL;
    /* glimagesink is a GstGLImageSinkBin, not a GstBaseSink. Both it and
     * plain base sinks expose last-sample as a boxed property; using the
     * property avoids an invalid GST_BASE_SINK cast on the bin wrapper. */
    if (!g_object_class_find_property(G_OBJECT_GET_CLASS(renderer->sink),
                                      "last-sample")) return NULL;
    GstSample *last = NULL;
    g_object_get(renderer->sink, "last-sample", &last, NULL);
    if (!last) return NULL;

    GstCaps *rgba_caps = gst_caps_new_simple("video/x-raw", "format",
                                              G_TYPE_STRING, "RGBA", NULL);
    GError *error = NULL;
    GstSample *converted = gst_video_convert_sample(last, rgba_caps,
                                                     1 * GST_SECOND, &error);
    gst_caps_unref(rgba_caps);
    gst_sample_unref(last);
    if (!converted) {
        logger_log(logger, LOGGER_ERR, "could not retain last video frame: %s",
                   error ? error->message : "conversion failed");
        g_clear_error(&error);
        return NULL;
    }

    GstVideoInfo info;
    if (!gst_video_info_from_caps(&info, gst_sample_get_caps(converted))) {
        gst_sample_unref(converted);
        return NULL;
    }
    GstVideoFrame frame;
    if (!gst_video_frame_map(&frame, &info, gst_sample_get_buffer(converted),
                             GST_MAP_READ)) {
        gst_sample_unref(converted);
        return NULL;
    }

    int w = GST_VIDEO_INFO_WIDTH(&info);
    int h = GST_VIDEO_INFO_HEIGHT(&info);
    size_t row_bytes = (size_t) w * 4;
    unsigned char *pixels = malloc(row_bytes * (size_t) h);
    if (pixels) {
        for (int y = 0; y < h; y++) {
            memcpy(pixels + (size_t) y * row_bytes,
                   (const unsigned char *) GST_VIDEO_FRAME_PLANE_DATA(&frame, 0)
                       + (size_t) y * GST_VIDEO_FRAME_PLANE_STRIDE(&frame, 0),
                   row_bytes);
        }
        *width = w;
        *height = h;
    }
    gst_video_frame_unmap(&frame);
    gst_sample_unref(converted);
    return pixels;
}

/* ------------------------------------------------------------------ misc */

unsigned int video_renderer_listen(void *loop, int id) {
    if (id < 0 || id >= NCODECS) return 0;
    if (!slot[id] || !slot[id]->bus) {
        logger_log(logger, LOGGER_ERR,
                   "video_renderer_listen: renderer %d destroyed after codec selection, watch not installed", id);
        return 0;
    }
    return (unsigned int) gst_bus_add_watch(slot[id]->bus,
                                            (GstBusFunc) pipeline_bus_callback,
                                            (gpointer) loop);
}

int video_renderer_active_id(void) {
    return renderer ? renderer->id : -1;
}

void video_renderer_reset_stats(void) {
    atomic_store_explicit(&total_dec_frames, 0, memory_order_relaxed);
    atomic_store_explicit(&total_sink_frames, 0, memory_order_relaxed);
}

void video_renderer_get_stats(unsigned long long *decoded_frames,
                              unsigned long long *rendered_frames) {
    if (decoded_frames)
        *decoded_frames = atomic_load_explicit(&total_dec_frames, memory_order_relaxed);
    if (rendered_frames)
        *rendered_frames = atomic_load_explicit(&total_sink_frames, memory_order_relaxed);
}

void video_renderer_set_window_handle(uintptr_t handle) {
    window_handle = handle;
}

void video_renderer_set_device_model(const char *model, const char *name) {
    (void) model; (void) name;
}

void video_renderer_set_caps_callback(video_caps_callback_t cb, void *ctx) {
    caps_cb = cb;
    caps_cb_ctx = ctx;
}

void video_renderer_set_first_frame_callback(video_first_frame_callback_t cb, void *ctx) {
    first_frame_cb = cb;
    first_frame_cb_ctx = ctx;
}

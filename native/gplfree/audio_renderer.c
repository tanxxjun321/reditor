/*
 * audio_renderer.c — AirMirror audio renderer.
 *
 * Fresh implementation for the AirMirror project: per-format GStreamer
 * pipelines  appsrc -> decoder -> audioconvert -> audioresample -> volume
 * -> level -> output, where the output is either the app's own AUHAL
 * clocked jitter buffer (via appsink) or a GStreamer sink element chosen at init
 * for diagnostics. Supports the two compression types seen on real
 * devices: ct 2 (ALAC 44.1k/16/2) and ct 8 (AAC-ELD 44.1k/2).
 */
#include <gst/gst.h>
#include <gst/app/gstappsrc.h>
#include <gst/app/gstappsink.h>
#include <string.h>

#include "audio_renderer.h"
#include "au_output.h"

#define NSECS_PER_SEC 1000000000ULL

/* format slots */
enum { FMT_AAC_ELD = 0, FMT_ALAC = 1, NFORMATS = 2 };

/* AirPlay compression type for each slot */
static const unsigned char slot_ct[NFORMATS] = { 8, 2 };
static const char *slot_desc[NFORMATS] = {
    "AAC-ELD 44100/2",
    "ALAC 44100/16/2",
};

/* appsrc caps per format; codec_data is the AirPlay-defined magic cookie */
static const char aac_eld_caps[] =
    "audio/mpeg,mpegversion=(int)4,channels=(int)2,rate=(int)44100,"
    "stream-format=raw,codec_data=(buffer)f8e85000";
static const char alac_caps[] =
    "audio/x-alac,mpegversion=(int)4,channels=(int)2,rate=(int)44100,"
    "stream-format=raw,codec_data=(buffer)"
    "00000024""616c6163""00000000""00000160""0010280a""0e0200ff"
    "00000000""00000000""0000ac44";
static const char *slot_caps[NFORMATS] = { aac_eld_caps, alac_caps };
static const char *slot_decoder[NFORMATS] = { "avdec_aac", "avdec_alac" };

typedef struct audio_pipeline_s {
    GstElement *pipeline;
    GstElement *appsrc;
    GstElement *volume;
    GstElement *appsink;     /* only in auhal mode, NULL otherwise */
    GstBus *bus;
} audio_pipeline_t;

static logger_t *logger = NULL;
static audio_pipeline_t *slot_pipelines[NFORMATS] = { NULL, NULL };
static audio_pipeline_t *active = NULL;
static int active_slot = -1;

static bool decoder_available[NFORMATS] = { false, false };
static bool auhal_mode = false;
static bool clock_sync[NFORMATS] = { false, false }; /* set PTS on buffers? */
static bool render_enabled = false;
static gdouble volume_level = 1.0;
static GstClockTime pipeline_base_time = GST_CLOCK_TIME_NONE;
/* Set by the bus watch before it wakes the host loop. The host consumes this
 * flag to distinguish an audio failure from a video pipeline failure. */
static bool pipeline_failed = false;
static gint64 output_stats_window_start = 0;

/* appsink callback: decoded PCM goes into the AUHAL output ring */
static GstFlowReturn appsink_sample_cb(GstElement *sink, gpointer user_data) {
    (void) user_data;
    GstSample *sample = NULL;
    g_signal_emit_by_name(sink, "pull-sample", &sample);
    if (!sample) return GST_FLOW_OK;
    GstBuffer *buf = gst_sample_get_buffer(sample);
    GstMapInfo info;
    if (buf && gst_buffer_map(buf, &info, GST_MAP_READ)) {
        /* F32LE stereo interleaved: 8 bytes per frame */
        au_output_write((const float *) info.data, (int) (info.size / 8));
        gint64 now = g_get_monotonic_time();
        if (!output_stats_window_start) output_stats_window_start = now;
        if (now - output_stats_window_start >= 5 * G_TIME_SPAN_SECOND) {
            unsigned long long underruns, underrun_frames, overruns, dropped, resets;
            unsigned buffered;
            au_output_get_stats(&underruns, &underrun_frames, &overruns,
                                &dropped, &resets, &buffered);
            logger_log(logger, LOGGER_INFO,
                       "audio output: buffered %u ms, underruns %llu (%llu frames), "
                       "overruns %llu (%llu dropped), resets %llu",
                       buffered * 1000 / 44100, underruns, underrun_frames,
                       overruns, dropped, resets);
            output_stats_window_start = now;
        }
        gst_buffer_unmap(buf, &info);
    }
    gst_sample_unref(sample);
    return GST_FLOW_OK;
}

/* -------------------------------------------------------- plugin checks */

static bool find_plugin(const char *name) {
    GstPlugin *plugin = gst_registry_find_plugin(gst_registry_get(), name);
    if (!plugin) return false;
    gst_object_unref(plugin);
    return true;
}

static bool find_decoder(const char *feature) {
    GstPluginFeature *f = gst_registry_find_feature(
        gst_registry_get(), feature, GST_TYPE_ELEMENT_FACTORY);
    if (!f) return false;
    gst_object_unref(f);
    return true;
}

bool gstreamer_init(void) {
    gst_init(NULL, NULL);
    const char *needed[] = { "app", "libav", "playback", "autodetect",
                             "videoparsersbad", NULL };
    bool ok = true;
    for (int i = 0; needed[i]; i++) {
        if (!find_plugin(needed[i])) {
            g_print("Required GStreamer plugin '%s' not found\n", needed[i]);
            ok = false;
        }
    }
    return ok;
}

/* ------------------------------------------------------------- bus watch */

static gboolean pipeline_bus_callback(GstBus *bus, GstMessage *message, void *loop) {
    switch (GST_MESSAGE_TYPE(message)) {
    case GST_MESSAGE_ERROR: {
        GError *err = NULL;
        gchar *debug = NULL;
        pipeline_failed = true;
        gst_message_parse_error(message, &err, &debug);
        logger_log(logger, LOGGER_ERR, "GStreamer error (audio): %s %s",
                   GST_MESSAGE_SRC_NAME(message), err->message);
        g_error_free(err);
        g_free(debug);
        if (active && active->appsrc) {
            gst_app_src_end_of_stream(GST_APP_SRC(active->appsrc));
        }
        gst_bus_set_flushing(bus, TRUE);
        if (active) gst_element_set_state(active->pipeline, GST_STATE_READY);
        g_main_loop_quit((GMainLoop *) loop);
        break;
    }
    case GST_MESSAGE_EOS:
        logger_log(logger, LOGGER_INFO, "GStreamer: End-Of-Stream (audio)");
        break;
    default:
        break;
    }
    return TRUE;
}

bool audio_renderer_take_error(void) {
    bool failed = pipeline_failed;
    pipeline_failed = false;
    return failed;
}

unsigned int audio_renderer_listen(void *loop, int id) {
    if (id < 0 || id >= NFORMATS || !slot_pipelines[id]) return 0;
    return (unsigned int) gst_bus_add_watch(slot_pipelines[id]->bus,
                                            (GstBusFunc) pipeline_bus_callback,
                                            (gpointer) loop);
}

/* ---------------------------------------------------------- construction */

void audio_renderer_init(logger_t *render_logger, const char *audiosink,
                         const bool *audio_sync, const bool *video_sync,
                         const char *artp_pipeline) {
    (void) artp_pipeline;   /* RTP forwarding is not used by AirMirror */
    logger = render_logger;
    auhal_mode = !strcmp(audiosink, "auhal");
    pipeline_failed = false;

    for (int i = 0; i < NFORMATS; i++) {
        decoder_available[i] = find_decoder(slot_decoder[i]);
        if (!decoder_available[i]) {
            logger_log(logger, LOGGER_INFO,
                       "*** GStreamer libav feature %s is missing, cannot decode %s",
                       slot_decoder[i], slot_desc[i]);
        }
    }

    GstClock *clock = gst_system_clock_obtain();
    g_object_set(clock, "clock-type", GST_CLOCK_TYPE_REALTIME, NULL);

    for (int i = 0; i < NFORMATS; i++) {
        slot_pipelines[i] = (audio_pipeline_t *) calloc(1, sizeof(audio_pipeline_t));

        GString *launch = g_string_new("appsrc name=audio_source ! queue ! ");
        if (decoder_available[i]) {
            g_string_append(launch, slot_decoder[i]);
            g_string_append(launch, " ! ");
        }
        g_string_append(launch, "audioconvert ! audioresample quality=10 ! ");
        g_string_append(launch, "volume name=volume ! level ! ");

        if (auhal_mode) {
            /* Schedule decoded PCM on the same REALTIME clock as video. The
             * AU ring adds a bounded prefill, matched by the video sink's
             * render-delay, instead of relying on network arrival timing. */
            g_string_append(launch, "appsink name=auhal_out emit-signals=true sync=true");
            clock_sync[i] = true;
        } else {
            g_string_append(launch, audiosink);
            /* ALAC follows the audio-sync setting, AAC the video-sync one */
            bool use_sync = (i == FMT_ALAC) ? *audio_sync : *video_sync;
            g_string_append(launch, use_sync ? " sync=true" : " sync=false");
            clock_sync[i] = use_sync;
        }

        GError *error = NULL;
        slot_pipelines[i]->pipeline = gst_parse_launch(launch->str, &error);
        if (error) {
            logger_log(logger, LOGGER_ERR,
                       "gst_parse_launch failed for audio pipeline %d: %s",
                       i + 1, error->message);
            g_clear_error(&error);
        }
        logger_log(logger, LOGGER_DEBUG, "GStreamer audio pipeline %d (%s): \"%s\"",
                   i + 1, slot_desc[i], launch->str);
        g_string_free(launch, TRUE);
        if (!slot_pipelines[i]->pipeline) {
            /* keep the slot NULL on failure: consumers treat a NULL slot as
             * "no pipeline" and degrade cleanly */
            free(slot_pipelines[i]);
            slot_pipelines[i] = NULL;
            continue;
        }

        gst_pipeline_use_clock(GST_PIPELINE_CAST(slot_pipelines[i]->pipeline), clock);
        slot_pipelines[i]->bus = gst_element_get_bus(slot_pipelines[i]->pipeline);
        slot_pipelines[i]->appsrc =
            gst_bin_get_by_name(GST_BIN(slot_pipelines[i]->pipeline), "audio_source");
        slot_pipelines[i]->volume =
            gst_bin_get_by_name(GST_BIN(slot_pipelines[i]->pipeline), "volume");
        if (slot_pipelines[i]->volume) {
            g_object_set(slot_pipelines[i]->volume, "volume", volume_level, NULL);
        }
        slot_pipelines[i]->appsink =
            gst_bin_get_by_name(GST_BIN(slot_pipelines[i]->pipeline), "auhal_out");
        if (slot_pipelines[i]->appsink) {
            GstCaps *caps = gst_caps_from_string(
                "audio/x-raw,format=F32LE,rate=44100,channels=2,layout=interleaved");
            gst_app_sink_set_caps(GST_APP_SINK(slot_pipelines[i]->appsink), caps);
            gst_caps_unref(caps);
            g_signal_connect(slot_pipelines[i]->appsink, "new-sample",
                             G_CALLBACK(appsink_sample_cb), NULL);
        }
        GstCaps *caps = gst_caps_from_string(slot_caps[i]);
        g_object_set(slot_pipelines[i]->appsrc, "caps", caps, "stream-type", 0,
                     "is-live", TRUE, "format", GST_FORMAT_TIME, NULL);
        gst_caps_unref(caps);
    }
    gst_object_unref(clock);
}

/* --------------------------------------------------------------- playback */

static int find_slot(unsigned char ct) {
    for (int i = 0; i < NFORMATS; i++) {
        if (slot_ct[i] == ct) return i;
    }
    return -1;
}

static void deactivate(void) {
    if (!active) return;
    if (active->appsink) au_output_stop();
    gst_app_src_end_of_stream(GST_APP_SRC(active->appsrc));
    gst_element_set_state(active->pipeline, GST_STATE_NULL);
    active = NULL;
    active_slot = -1;
}

void audio_renderer_stop(void) {
    deactivate();
}

void audio_renderer_start(unsigned char *ct) {
    int id = find_slot(*ct);
    if (id < 0 || !slot_pipelines[id]) {
        logger_log(logger, LOGGER_ERR, "unknown audio compression type ct = %d", *ct);
        return;
    }
    render_enabled = decoder_available[id];
    if (!render_enabled) {
        logger_log(logger, LOGGER_INFO, "*** decoder for %s unavailable, audio muted",
                   slot_desc[id]);
    }
    if (active && active != slot_pipelines[id]) {
        deactivate();
        logger_log(logger, LOGGER_INFO, "changed audio connection, format %s",
                   slot_desc[id]);
    } else if (!active) {
        logger_log(logger, LOGGER_INFO, "start audio connection, format %s",
                   slot_desc[id]);
    } else {
        return;   /* same format already running */
    }
    active = slot_pipelines[id];
    active_slot = id;
    output_stats_window_start = 0;
    gst_element_set_state(active->pipeline, GST_STATE_PLAYING);
    pipeline_base_time = gst_element_get_base_time(active->appsrc);
    if (active->appsink && au_output_start() != 0) {
        logger_log(logger, LOGGER_ERR, "auhal: AUHAL output start failed");
    }
}

/* first byte sanity check per format: ALAC frames start 0x20; AAC-ELD
 * headers are 0x8c-0x8e on modern devices, 0x80-0x82 on iOS 9/10 */
static bool frame_first_byte_valid(int slot, unsigned char first) {
    if (slot == FMT_ALAC) return first == 0x20;
    return first == 0x8c || first == 0x8d || first == 0x8e ||
           first == 0x80 || first == 0x81 || first == 0x82;
}

void audio_renderer_render_buffer(unsigned char *data, int *data_len,
                                  unsigned short *seqnum, uint64_t *ntp_time) {
    (void) seqnum;
    if (!render_enabled || !active || !data_len || *data_len <= 0 ||
        active_slot < 0) return;

    int id = active_slot;

    GstClockTime pts = (GstClockTime) *ntp_time;
    bool pts_valid = true;
    if (clock_sync[id]) {
        if (pts < pipeline_base_time) {
            /* A newly created audio pipeline can start after the sender's
             * current timeline. Play that startup tail immediately instead of
             * dropping it; later packets resume clocked presentation. */
            pts_valid = false;
        } else {
            pts -= pipeline_base_time;
        }
    }
    if (!frame_first_byte_valid(id, data[0])) {
        logger_log(logger, LOGGER_ERR,
                   "*** ERROR invalid audio frame (ct %d) skipped, first byte 0x%02x",
                   slot_ct[id], (unsigned int) data[0]);
        return;
    }
    GstBuffer *buffer = gst_buffer_new_allocate(NULL, *data_len, NULL);
    if (clock_sync[id] && pts_valid) GST_BUFFER_PTS(buffer) = pts;
    gst_buffer_fill(buffer, 0, data, *data_len);
    GstFlowReturn flow = gst_app_src_push_buffer(GST_APP_SRC(active->appsrc), buffer);
    if (flow != GST_FLOW_OK) {
        logger_log(logger, LOGGER_WARNING, "audio appsrc rejected buffer: %s",
                   gst_flow_get_name(flow));
        if (flow != GST_FLOW_FLUSHING && active->pipeline) {
            GST_ELEMENT_ERROR(active->pipeline, STREAM, FAILED,
                              ("audio appsrc push failed: %s", gst_flow_get_name(flow)),
                              (NULL));
        }
    }
}

/* ------------------------------------------------------------------ misc */

void audio_renderer_set_volume(double volume) {
    volume = (volume > 10.0) ? 10.0 : volume;
    volume = (volume < 0.0) ? 0.0 : volume;
    volume_level = (gdouble) volume;
    for (int i = 0; i < NFORMATS; i++) {
        if (slot_pipelines[i] && slot_pipelines[i]->volume) {
            g_object_set(slot_pipelines[i]->volume, "volume", volume_level, NULL);
        }
    }
}

void audio_renderer_flush(void) {
}

void audio_renderer_reset_output(void) {
    if (active && active->appsink) au_output_reset();
}

void audio_renderer_rebind_output(void) {
    /* the HALOutput AU binds the default device at creation and does not
     * follow device changes; destroying it makes the next start rebind.
     * Must be called between stop and start. */
    if (slot_pipelines[0] && slot_pipelines[0]->appsink) au_output_destroy();
}

void audio_renderer_destroy(void) {
    deactivate();
    for (int i = 0; i < NFORMATS; i++) {
        audio_pipeline_t *p = slot_pipelines[i];
        if (!p) continue;
        if (p->bus) gst_object_unref(p->bus);
        if (p->volume) gst_object_unref(p->volume);
        if (p->appsink) gst_object_unref(p->appsink);
        if (p->appsrc) gst_object_unref(p->appsrc);
        if (p->pipeline) gst_object_unref(p->pipeline);
        free(p);
        slot_pipelines[i] = NULL;
    }
    au_output_destroy();
}

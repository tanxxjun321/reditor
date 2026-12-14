/* Regression: an audio bus error must rebuild and resume the audio renderer,
 * rather than falling into the host's video-only recovery path. Include the
 * audio implementation to inject a bus error without a production test hook. */
#include "../gplfree/audio_renderer.c"
#include "../airplay_bridge.mm"

int main() {
    if (!gstreamer_init()) {
        fprintf(stderr, "FAIL: could not initialize GStreamer\n");
        return 2;
    }

    g_logger = logger_init();
    logger_set_callback(g_logger, bridge_log_callback, nullptr);
    g_audio_sink_name = "fakesink";
    /* A live, clock-synced fakesink legitimately remains PAUSED for preroll
     * until encoded audio arrives. Disable sync to test lifecycle recovery
     * without requiring a valid AAC payload fixture. */
    g_audio_sync = false;
    g_video_sync = false;
    g_running = true;
    g_audio_ct = 8;  /* AAC-ELD */
    audio_renderer_init(g_logger, g_audio_sink_name.c_str(),
                        &g_audio_sync, &g_video_sync, "");

    unsigned char ct = g_audio_ct.load();
    audio_renderer_start(&ct);
    g_audio_active = true;
    if (!active || active_slot != FMT_AAC_ELD) {
        fprintf(stderr, "FAIL: audio test pipeline did not start\n");
        return 2;
    }

    GMainLoop *loop = g_main_loop_new(nullptr, FALSE);
    GstMessage *message = gst_message_new_error(
        GST_OBJECT(active->pipeline),
        g_error_new_literal(GST_STREAM_ERROR, GST_STREAM_ERROR_FAILED,
                            "injected audio recovery test error"),
        g_strdup("audio_error_recovery_test"));
    pipeline_bus_callback(active->bus, message, loop);
    gst_message_unref(message);
    g_main_loop_unref(loop);

    if (!audio_renderer_take_error()) {
        fprintf(stderr, "FAIL: audio bus error was not reported to the host\n");
        return 1;
    }
    if (audio_renderer_take_error()) {
        fprintf(stderr, "FAIL: audio error latch was not cleared\n");
        return 1;
    }

    rebuild_audio_renderer();

    GstState state = GST_STATE_NULL;
    GstStateChangeReturn state_rc = GST_STATE_CHANGE_FAILURE;
    if (!g_audio_active || !active || active_slot != FMT_AAC_ELD) {
        fprintf(stderr, "FAIL: audio renderer was not reactivated\n");
        return 1;
    }
    state_rc = gst_element_get_state(active->pipeline, &state, nullptr, GST_SECOND);
    /* Live appsrc may await its first post-recovery packet in PAUSED/preroll.
     * Both that state and PLAYING prove the pipeline left the failed READY
     * state and accepted the host's PLAYING request. */
    bool resumed = state == GST_STATE_PLAYING ||
                   (state == GST_STATE_PAUSED && state_rc == GST_STATE_CHANGE_ASYNC);
    if (!resumed) {
        fprintf(stderr, "FAIL: rebuilt audio pipeline did not resume (state=%s, rc=%d)\n",
                gst_element_state_get_name(state), state_rc);
        return 1;
    }
    if (audio_renderer_take_error() || video_renderer_take_error()) {
        fprintf(stderr, "FAIL: audio recovery leaked into another recovery path\n");
        return 1;
    }

    g_audio_active = false;
    g_running = false;
    audio_renderer_stop();
    audio_renderer_destroy();

    audio_renderer_init(g_logger, "auhal", &g_audio_sync, &g_video_sync, "");
    if (!clock_sync[FMT_AAC_ELD] || !clock_sync[FMT_ALAC]) {
        fprintf(stderr, "FAIL: AUHAL output is not using the shared presentation clock\n");
        return 1;
    }
    audio_renderer_destroy();
    logger_destroy(g_logger);
    g_logger = nullptr;
    return 0;
}

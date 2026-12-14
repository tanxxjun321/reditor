/* Regression: rebuilding a live renderer must display the last good frame
 * until the replacement pipeline presents its first decoded buffer. */
#include "../airplay_bridge.mm"
#include <gst/app/gstappsink.h>
#include <chrono>
#include <cstdlib>
#include <future>

static void drain_main_queue() {
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, false);
}

static GstSample *make_encoded_frame() {
    GError *error = NULL;
    GstElement *pipeline = gst_parse_launch(
        "videotestsrc num-buffers=1 pattern=smpte ! "
        "video/x-raw,format=I420,width=64,height=64,framerate=30/1 ! "
        "x264enc speed-preset=ultrafast tune=zerolatency key-int-max=1 ! "
        "h264parse ! video/x-h264,stream-format=byte-stream,alignment=au ! "
        "appsink name=encoded_sink", &error);
    if (!pipeline) {
        fprintf(stderr, "FAIL: could not build frame generator: %s\n",
                error ? error->message : "unknown error");
        g_clear_error(&error);
        return NULL;
    }
    GstElement *sink = gst_bin_get_by_name(GST_BIN(pipeline), "encoded_sink");
    gst_element_set_state(pipeline, GST_STATE_PLAYING);
    GstSample *sample = gst_app_sink_try_pull_sample(GST_APP_SINK(sink), 2 * GST_SECOND);
    gst_element_set_state(pipeline, GST_STATE_NULL);
    gst_object_unref(sink);
    gst_object_unref(pipeline);
    return sample;
}

static bool push_encoded_frame(GstSample *sample) {
    GstBuffer *buffer = gst_sample_get_buffer(sample);
    GstMapInfo map;
    if (!buffer || !gst_buffer_map(buffer, &map, GST_MAP_READ)) return false;
    int len = (int) map.size;
    int nal_count = 1;
    uint64_t pts = 0;
    video_renderer_render_buffer(map.data, &len, &nal_count, &pts);
    gst_buffer_unmap(buffer, &map);
    return true;
}

static bool wait_for_frames_seen() {
    for (int i = 0; i < 20 && !g_video_frames_seen; i++) drain_main_queue();
    return g_video_frames_seen;
}

int main() {
    const char *test_sink = getenv("AIRMIRROR_TEST_SINK");
    setenv("AIRMIRROR_SINK", test_sink && *test_sink ? test_sink : "fakesink", 1);
    if (!gstreamer_init()) {
        fprintf(stderr, "FAIL: could not initialize GStreamer\n");
        return 2;
    }
    g_logger = logger_init();
    g_video_sync = false;
    GstSample *encoded = make_encoded_frame();
    if (!encoded) {
        fprintf(stderr, "FAIL: could not generate an H.264 keyframe\n");
        return 2;
    }

    g_video_frames_seen = false;
    video_renderer_set_first_frame_callback(on_first_video_frame, nullptr);
    NSView *view = make_video_view();
    (void) view;
    start_video_renderer();
    video_geometry_t geom = {};
    geom.width_source = geom.width = 64;
    geom.height_source = geom.height = 64;
    if (video_renderer_choose_codec_and_size(false, false, &geom) < 0 ||
        !push_encoded_frame(encoded) || !wait_for_frames_seen()) {
        fprintf(stderr, "FAIL: test setup did not present the initial frame\n");
        return 2;
    }

    /* Keep the geometry for the production rebuild path used on rotation. */
    g_last_geom = geom;
    g_have_geom = true;
    g_last_is_h265 = false;

    /* Run the production rebuild off the main thread and deliberately do not
     * drain the main queue while waiting. The old dispatch_sync implementation
     * deadlocks here in exactly the same way as Stop joining the GLib thread. */
    auto rebuild = std::async(std::launch::async, [] {
        rebuild_video_pipeline();
    });
    if (rebuild.wait_for(std::chrono::seconds(2)) != std::future_status::ready) {
        fprintf(stderr, "FAIL: renderer rebuild synchronously waits for the main thread\n");
        std::_Exit(1);  /* the blocked worker cannot be joined */
    }
    rebuild.get();
    drain_main_queue();

    if (g_cover_view.hidden != NO || !g_cover_view.layer.contents) {
        fprintf(stderr,
                "FAIL: renderer restart has no retained frame; the mirrored "
                "picture disappears until the next decoded frame\n");
        return 1;
    }

    if (!push_encoded_frame(encoded)) return 2;
    for (int i = 0; i < 20 && !g_cover_view.hidden; i++) drain_main_queue();
    if (!g_cover_view.hidden) {
        fprintf(stderr, "FAIL: retained frame was not removed by new video\n");
        return 1;
    }

    gst_sample_unref(encoded);
    video_renderer_destroy();
    return 0;
}

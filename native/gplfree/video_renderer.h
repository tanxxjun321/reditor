/*
 * video_renderer.h — AirMirror mirror-mode video renderer API.
 *
 * Fresh implementation for the AirMirror project (not derived from
 * UxPlay/RPiPlay code). Covers only the GStreamer mirror pipeline the
 * airplay bridge uses: appsrc -> parser -> decoder -> converter -> sink
 * embedded in an NSView. No HLS, cover art or X11 support.
 */
#ifndef VIDEO_RENDERER_H
#define VIDEO_RENDERER_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdbool.h>
#include <stdint.h>
#include "../uxplay/lib/logger.h"

/* image transforms applied between decode and sink */
typedef enum videoflip_e {
    NONE,
    LEFT,
    RIGHT,
    INVERT,
    VFLIP,
    HFLIP,
} videoflip_t;

/* stream geometry reported by the client during setup */
typedef struct video_geometry_s {
    int width_source;
    int height_source;
    int x_offset;
    int y_offset;
    int width;
    int height;
} video_geometry_t;

typedef struct video_renderer_s video_renderer_t;

/* Build the mirror pipelines (one per codec: h264 always, h265 when
 * h265_support is set). The parser/decoder/converter/sink strings are
 * written for h264; codec names inside them are swapped for the h265
 * pipeline. Pipelines are left in READY state; playback begins in
 * video_renderer_choose_codec_and_size. */
void video_renderer_init(logger_t *logger, const char *server_name,
                         videoflip_t videoflip[2], const char *parser,
                         const char *rtp_pipeline, const char *decoder,
                         const char *converter, const char *videosink,
                         const char *videosink_options,
                         bool initial_fullscreen, bool video_sync,
                         bool h265_support, bool coverart_support,
                         unsigned int playbin_version, const char *uri);

/* Reset to "waiting for codec selection"; does not change pipeline state. */
void video_renderer_start(void);
/* End the active stream: EOS the appsrc and NULL the pipeline. */
void video_renderer_stop(void);
/* Tear down all pipelines. */
void video_renderer_destroy(void);

void video_renderer_pause(void);
void video_renderer_resume(void);
void video_renderer_flush(void);

/* Feed one access unit (annex-B NAL stream). *ntp_time is the presentation
 * time in nanoseconds on the shared realtime clock. Returns 0 normally, or
 * the amount by which the timestamp predates the pipeline base time (frame
 * rejected; caller may want to rebuild). */
uint64_t video_renderer_render_buffer(unsigned char *data, int *data_len,
                                      int *nal_count, uint64_t *ntp_time);
/* Like render_buffer but pushes without a timestamp (immediate display),
 * for replaying packets buffered across a pipeline rebuild. */
uint64_t video_renderer_render_buffer_replay(unsigned char *data, int *data_len,
                                             int *nal_count, uint64_t *ntp_time);

/* Copy the last sample presented by the active sink as tightly packed RGBA
 * (width * 4 bytes per row). Used to retain the picture during a rebuild.
 * Returns a malloc'd buffer owned by the caller, or NULL if unavailable. */
unsigned char *video_renderer_copy_last_frame_rgba(int *width, int *height);

/* Select the codec pipeline and start playback. geometry is only logged.
 * Returns 0 on success (or when the codec was already active), -1 when the
 * requested codec is unavailable or another codec is already active. */
int video_renderer_choose_codec_and_size(bool video_is_jpeg, bool video_is_h265,
                                         video_geometry_t *video_geometry);

/* Install a GLib bus watch for renderer <id> on the given GMainLoop;
 * returns the GSource id, or 0 if that renderer no longer exists (it is
 * destroyed once another codec is selected). */
unsigned int video_renderer_listen(void *loop, int id);
/* Return and clear the error latched by the video bus watch. */
bool video_renderer_take_error(void);
/* Id of the codec-selected active renderer, -1 before selection. */
int video_renderer_active_id(void);
/* Cumulative decoded/presented frames for the current client. These survive
 * renderer rebuilds; reset them on a new connection. */
void video_renderer_reset_stats(void);
void video_renderer_get_stats(unsigned long long *decoded_frames,
                              unsigned long long *rendered_frames);

/* Supply the NSView* the videosink should embed into, before the sink
 * asks for its window handle. */
void video_renderer_set_window_handle(uintptr_t handle);

/* Unused on macOS mirror mode; kept for the bridge interface. */
void video_renderer_set_device_model(const char *model, const char *name);

/* Host notifications: negotiated size changes, and a one-shot signal for
 * the first buffer reaching the sink after each (re)start. */
typedef void (*video_caps_callback_t)(int width, int height, void *ctx);
void video_renderer_set_caps_callback(video_caps_callback_t cb, void *ctx);
typedef void (*video_first_frame_callback_t)(void *ctx);
void video_renderer_set_first_frame_callback(video_first_frame_callback_t cb, void *ctx);

#ifdef __cplusplus
}
#endif

#endif /* VIDEO_RENDERER_H */

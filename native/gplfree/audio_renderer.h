/*
 * audio_renderer.h — AirMirror audio renderer API.
 *
 * Fresh implementation for the AirMirror project (not derived from
 * UxPlay/RPiPlay code). Decodes AirPlay audio (ALAC / AAC-ELD) with
 * GStreamer and plays through either the app's own AUHAL output
 * (au_output.c) or a GStreamer sink for diagnostics.
 */
#ifndef AUDIO_RENDERER_H
#define AUDIO_RENDERER_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdbool.h>
#include <stdint.h>
#include "../uxplay/lib/logger.h"

/* gst_init + required-plugin check. Returns false if plugins are missing. */
bool gstreamer_init(void);

/* Build one pipeline per supported compression type. audiosink "auhal"
 * routes decoded PCM (F32LE/44.1k/stereo) through an appsink into the
 * AUHAL output; any other value is appended to the pipeline as the sink
 * element. audio_sync/video_sync select whether the sink presents buffers
 * on the shared clock (AUHAL appsink mode is always clocked; its bounded
 * prefill is matched by the video sink). artp_pipeline is accepted for
 * interface compatibility but not implemented. */
void audio_renderer_init(logger_t *logger, const char *audiosink,
                         const bool *audio_sync, const bool *video_sync,
                         const char *artp_pipeline);

/* Start (or switch to) the pipeline for the announced compression type:
 * ct 2 = ALAC, ct 8 = AAC-ELD. */
void audio_renderer_start(unsigned char *compression_type);
void audio_renderer_stop(void);

/* Feed one encoded audio frame; *ntp_time is in nanoseconds on the
 * shared realtime clock. */
void audio_renderer_render_buffer(unsigned char *data, int *data_len,
                                  unsigned short *seqnum, uint64_t *ntp_time);

/* Linear gain, clamped to 0..10. */
void audio_renderer_set_volume(double volume);

void audio_renderer_flush(void);

/* auhal mode only: clear the output ring (discontinuity recovery), and
 * drop the AU so the next start rebinds to the current default device. */
void audio_renderer_reset_output(void);
void audio_renderer_rebind_output(void);

void audio_renderer_destroy(void);

/* Install a GLib bus watch for format slot <id>; returns the GSource id. */
unsigned int audio_renderer_listen(void *loop, int id);
/* Return and clear the error latched by the audio bus watch. Called by the
 * host after its main loop wakes so audio and video recovery stay separate. */
bool audio_renderer_take_error(void);

#ifdef __cplusplus
}
#endif

#endif /* AUDIO_RENDERER_H */

/*
 * airplay_bridge.mm — AirPlay receiver bridge for AirMirror.
 *
 * Wraps the UxPlay core (native/uxplay/lib, LGPL-2.1+) and the app's own
 * GStreamer renderers (native/gplfree/, written for this project) behind
 * a small C API. Wiring below is a reduced version of uxplay.cpp:
 * mirroring (H.264/H.265) + AAC/ALAC audio only, no HLS, no cover-art.
 *
 * Rendering: the video pipeline is a GStreamer appsrc -> parser -> decoder
 * -> converter -> sink chain embedded in an NSView (GstVideoOverlay).
 * Audio plays via the app's own AUHAL output (gplfree/au_output.c).
 */

#import <Cocoa/Cocoa.h>
#import <UserNotifications/UserNotifications.h>
#include <CoreAudio/CoreAudio.h>
#include <IOKit/pwr_mgt/IOPMLib.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <vector>

#include <gst/gst.h>

#include "airplay_bridge.h"

extern "C" {
#include "uxplay/lib/raop.h"
#include "uxplay/lib/dnssd.h"
#include "uxplay/lib/logger.h"
#include "gplfree/crypto.h"        /* get_random_bytes */
#include "gplfree/video_renderer.h"
#include "gplfree/audio_renderer.h"
#include "gplfree/au_output.h"
}

/* ------------------------------------------------------------------ state */

static std::atomic<bool>  g_running{false};
static ap_event_cb        g_event_cb = nullptr;
static void              *g_event_ctx = nullptr;

static raop_t            *g_raop = nullptr;
static dnssd_t           *g_dnssd = nullptr;
static logger_t          *g_logger = nullptr;

static GMainLoop         *g_loop = nullptr;      /* only touched by loop thread + stop */
static std::thread        g_loop_thread;
static guint              g_video_watch = 0;
static guint              g_audio_watch0 = 0;
static guint              g_audio_watch1 = 0;

static std::atomic<int>   g_open_connections{0};
static std::mutex         g_display_sleep_mtx;
static IOPMAssertionID    g_display_sleep_assertion = kIOPMNullAssertionID;
static uint64_t           g_clock_offset = 0;    /* remote->local NTP offset   */
static std::mutex         g_clock_mtx;
static std::atomic<double> g_volume{1.0};        /* client-driven linear volume */
static std::atomic<double> g_user_gain{1.0};     /* app-side gain multiplier    */

/* Serializes encoded-audio input with renderer stop/restart/destruction.
 * Volume changes also take this lock because they touch pipeline elements. */
static std::mutex         g_audio_renderer_mtx;

static void apply_volume_locked() {
    double v = g_volume.load() * g_user_gain.load();
    if (v < 0.0) v = 0.0;
    audio_renderer_set_volume(v);   /* renderer clamps to <= 10.0 */
}

static void apply_volume() {
    std::lock_guard<std::mutex> lk(g_audio_renderer_mtx);
    apply_volume_locked();
}

static bool               g_audio_sync = true;
/* Video must run clock-synced (sync=true): buffers then carry the sender's
 * NTP-derived PTS and the sink presents on the same REALTIME clock as the
 * audio sink, so A/V stay aligned and late frames get dropped via QoS.
 * With sync=false the video queue accumulates whenever decode momentarily
 * lags and latency grows unboundedly (no timestamps, no frame dropping). */
static bool               g_video_sync = true;

static void              *g_video_view = nullptr; /* NSView* from Avalonia     */
static NSView            *g_cover_view = nil;     /* black cover over the sink */
static std::atomic<bool>  g_video_frames_seen{false};
static std::string        g_server_name;
static std::string        g_audio_sink_name;

static std::atomic<unsigned char> g_audio_ct{0};  /* active stream's codec      */
static std::atomic<bool>  g_audio_active{false};
static std::atomic<unsigned> g_audio_restart_src{0};  /* 去抖:有pending的重启任务 */

/* client access password (digest auth); protected for UI-thread writes     */
static std::mutex         g_password_mtx;
static std::string        g_password;

/* cumulative mirror-stream counters, reset at start and per client         */
static std::atomic<uint64_t> g_stat_frames{0};
static std::atomic<uint64_t> g_stat_bytes{0};

/* ------------------------------------------------------------- utilities */

static void emit(ap_event_t ev, const char *info = nullptr, int w = 0, int h = 0) {
    ap_event_cb cb = g_event_cb;
    if (cb) cb(g_event_ctx, ev, info, w, h);
}

/* Keep the display awake only while at least one AirPlay client is connected.
 * This inhibits idle display sleep, not a user-initiated sleep or lid close. */
static void set_display_sleep_inhibited(bool inhibited) {
    std::lock_guard<std::mutex> lk(g_display_sleep_mtx);
    if (inhibited) {
        if (g_display_sleep_assertion != kIOPMNullAssertionID) return;
        IOReturn rc = IOPMAssertionCreateWithName(
            kIOPMAssertPreventUserIdleDisplaySleep, kIOPMAssertionLevelOn,
            CFSTR("AirMirror is actively mirroring"), &g_display_sleep_assertion);
        if (rc != kIOReturnSuccess) {
            g_display_sleep_assertion = kIOPMNullAssertionID;
            emit(AP_EV_LOG, "failed to inhibit idle display sleep");
        }
    } else if (g_display_sleep_assertion != kIOPMNullAssertionID) {
        IOPMAssertionRelease(g_display_sleep_assertion);
        g_display_sleep_assertion = kIOPMNullAssertionID;
    }
}

static void bridge_log_callback(void *cls, int level, const char *msg) {
    (void) cls; (void) level;
    if (msg) emit(AP_EV_LOG, msg);
}

static std::string config_dir() {
    const char *home = getenv("HOME");
    std::string base = (home ? home : ".");
    std::string dir = base + "/Library/Application Support/AirMirror";
    /* one-time migration from the pre-rename REditor directory: preserves
     * the stable AirPlay device id and pairing key */
    std::string old = base + "/Library/Application Support/REditor";
    struct stat st;
    if (stat(dir.c_str(), &st) != 0 && stat(old.c_str(), &st) == 0)
        rename(old.c_str(), dir.c_str());
    return dir;
}

/* persistent random (locally-administered) MAC = stable AirPlay device id */
static std::string load_or_create_mac() {
    std::string dir = config_dir();
    std::string path = dir + "/airplay_device_id";
    if (FILE *f = fopen(path.c_str(), "r")) {
        char buf[32] = {0};
        if (fgets(buf, sizeof(buf), f) && strlen(buf) >= 17) {
            fclose(f);
            return std::string(buf, 17);
        }
        fclose(f);
    }
    unsigned char rnd[6];
    get_random_bytes(rnd, sizeof(rnd));
    rnd[0] = (rnd[0] & ~0x01) | 0x02;   /* locally administered, unicast */
    char mac[18];
    snprintf(mac, sizeof(mac), "%02x:%02x:%02x:%02x:%02x:%02x",
             rnd[0], rnd[1], rnd[2], rnd[3], rnd[4], rnd[5]);
    std::string cmd = "mkdir -p \"" + dir + "\"";
    if (system(cmd.c_str()) == 0) {
        if (FILE *f = fopen(path.c_str(), "w")) {
            fputs(mac, f);
            fclose(f);
        }
    }
    return std::string(mac);
}

static std::vector<char> parse_hw_addr(const std::string &str) {
    std::vector<char> hw;
    for (size_t i = 0; i + 1 < str.length(); i += 3)
        hw.push_back((char) strtol(str.substr(i, 2).c_str(), nullptr, 16));
    return hw;
}

/* ---------------------------------------------------- clock offset sanity */

#define AP_SANITY_SKEW_NS   5000000000LL   /* |pts - local|   >  5s => resync       */

/* The sender->local clock offset is (re)adopted from the current packet
 * whenever there is none, or when the mapped PTS lands more than
 * AP_SANITY_SKEW_NS from the local clock (client re-based its clock across
 * lock/unlock, or the NTP sync_offset was polluted under congestion).
 * Packets are NEVER dropped here: the frame data is always valid — a wrong
 * offset merely shifts the whole presentation timeline (audio and video
 * together, so A/V sync is preserved) and the next packet re-converges via
 * the skew check, while a dropped frame in a VFR stream is never re-sent
 * (observed: permanent black screen / missing settled frame when a static
 * screen's tail frames fell into a resync window). Stale frames (sender
 * backlog) need no handling at all: the sink fast-forwards through them
 * (see cb_video_process). */
static void clock_offset_adopt(uint64_t remote, uint64_t local) {
    g_clock_offset = (uint64_t) ((int64_t) local - (int64_t) remote);
}

static void clock_offset_reset() {
    std::lock_guard<std::mutex> lk(g_clock_mtx);
    g_clock_offset = 0;
}

static void clock_offset_adjust(uint64_t delta) {
    std::lock_guard<std::mutex> lk(g_clock_mtx);
    g_clock_offset += delta;
}

/* Maps the packet's remote timestamp to the local clock domain in place. */
static void map_pts(uint64_t *remote, uint64_t local) {
    std::lock_guard<std::mutex> lk(g_clock_mtx);
    if (!g_clock_offset)
        clock_offset_adopt(*remote, local);
    uint64_t pts = *remote + g_clock_offset;
    int64_t skew = (int64_t) pts - (int64_t) local;
    if (skew > AP_SANITY_SKEW_NS || skew < -AP_SANITY_SKEW_NS) {
        emit(AP_EV_LOG, "clock skew detected, resyncing sender clock offset");
        clock_offset_adopt(*remote, local);
        pts = *remote + g_clock_offset;
    }
    *remote = pts;
}

/* ------------------------------------------------ default output tracking */

/* 音频管线控制全部收敛到 GLib 线程串行执行。
 *
 * 背景:CoreAudio 的 AudioOutputUnitStart/Stop 被不同线程并发调用会死锁
 * CoreAudio HAL(macOS 13+,Apple Silicon 专属;Qt QTBUG-111567、JUCE 均有
 * 报告)。死锁蔓延进内核音频驱动工作队列后无法回收,会触发 SoC watchdog
 * 整机复位——在病态音频配置(如无输出流的多输出设备 + DP 显示器音频)的
 * 机器上实测发生。此前 cb_audio_get_format 跑在 raop 网络线程、
 * default_output_changed_cb 跑在 CoreAudio 通知线程,两者可并发
 * stop/start 同一管线,正是该死锁的调用形态。 */
static gboolean audio_start_cb(gpointer) {
    std::lock_guard<std::mutex> lk(g_audio_renderer_mtx);
    if (g_running) {
        unsigned char ct = g_audio_ct.load();
        audio_renderer_start(&ct);
        g_audio_active = true;
        apply_volume_locked();
    }
    return G_SOURCE_REMOVE;
}

static gboolean audio_restart_cb(gpointer) {
    g_audio_restart_src = 0;
    std::lock_guard<std::mutex> lk(g_audio_renderer_mtx);
    if (g_running && g_audio_active) {
        emit(AP_EV_LOG, "default audio output changed; restarting audio renderer");
        audio_renderer_stop();
        /* auhal 模式下 AU 固定在创建时的默认设备上(HALOutput 不跟随系统
         * 默认设备变化),销毁后由 start 重建绑定到新设备;osxaudiosink
         * 模式下为 no-op */
        audio_renderer_rebind_output();
        unsigned char ct = g_audio_ct.load();
        audio_renderer_start(&ct);
        apply_volume_locked();
    }
    return G_SOURCE_REMOVE;
}

static gboolean audio_stop_cb(gpointer) {
    std::lock_guard<std::mutex> lk(g_audio_renderer_mtx);
    audio_renderer_stop();
    g_audio_active = false;
    return G_SOURCE_REMOVE;
}

/* Audio errors must not take the video pipeline down with them. Recreate both
 * audio format slots, then resume the format that was active before the bus
 * error. Must run on the GLib loop thread. */
static void rebuild_audio_renderer() {
    std::lock_guard<std::mutex> lk(g_audio_renderer_mtx);
    bool resume = g_running && g_audio_active;
    unsigned char ct = g_audio_ct.load();
    g_audio_active = false;

    audio_renderer_stop();
    audio_renderer_destroy();
    audio_renderer_init(g_logger, g_audio_sink_name.c_str(),
                        &g_audio_sync, &g_video_sync, "");

    if (resume && (ct == 2 || ct == 8)) {
        audio_renderer_start(&ct);
        g_audio_active = true;
    }
    apply_volume_locked();
}

/* osxaudiosink binds the output device when the pipeline opens and does NOT
 * follow macOS default-output changes (e.g. plugging in headphones) while
 * playing. Listen for the change ourselves and restart the audio renderer,
 * which reopens the sink on the current default device.
 * 本回调跑在 CoreAudio 线程,绝不可在此直接操作管线;设备抖动(插拔、
 * DP 显示器音频协商)常一次来一串通知,去抖 500ms 合并为一次重启。 */
static OSStatus default_output_changed_cb(AudioObjectID, UInt32,
                                          const AudioObjectPropertyAddress *, void *) {
    if (g_running && g_audio_active && g_loop) {
        unsigned prev = g_audio_restart_src.exchange(1);
        if (prev) return noErr;   /* 已有一个待执行的重启,本次通知被合并 */
        g_timeout_add(500, audio_restart_cb, nullptr);
    }
    return noErr;
}

static const AudioObjectPropertyAddress kDefaultOutputAddr = {
    kAudioHardwarePropertyDefaultOutputDevice,
    kAudioObjectPropertyScopeGlobal,
    kAudioObjectPropertyElementMain
};

/* ------------------------------------------------------- renderer control */

/* Decoder: SOFTWARE ("avdec_h264", single-threaded). Chosen over hardware
 * vtdec for two structural reasons, verified by local reproduction:
 * - no tail hold: vtdec's async queue keeps the last ~3 frames until later
 *   input or a drain, and on this VFR stream (static screen) that input
 *   never comes, so the mirror froze just before the settled image. avdec
 *   with max-threads=1 emits every frame immediately on an IPPP stream.
 *   Every injection-based drain (AUD, duplicate frames, EOS+FLUSH) wedged
 *   vtdec's state machine under real-world timing.
 * - absorbs mid-stream resolution changes natively (vtdec corrupted its
 *   heap on a new SPS, which is why the pipeline-rebuild path exists; the
 *   rebuild is kept anyway as the generic reset mechanism).
 * Cost: CPU decode (a few % on Apple Silicon at 1184x2560) and a system-
 * memory upload to the GL sink instead of a zero-copy path. The decoder is
 * overridable via AIRMIRROR_DECODER for A/B comparison. */

/* video packets buffered while the pipeline is rebuilt (rotation) */
#define AP_MAX_PENDING_VIDEO_BYTES   (64ULL * 1024ULL * 1024ULL)
#define AP_MAX_PENDING_VIDEO_SPAN_NS 2000000000ULL

struct PendingPacket {
    std::vector<unsigned char> data;
    int      nal_count = 0;
    uint64_t pts       = 0;    /* already mapped to local time */
};
static std::mutex           g_video_mtx;          /* guards video input state below */
static std::mutex           g_video_renderer_mtx; /* serializes input and teardown */
static std::vector<PendingPacket> g_pending_video;
static size_t               g_pending_video_bytes = 0;
static bool                 g_have_geom = false;
static video_geometry_t     g_last_geom = {};
static bool                 g_last_is_h265 = false;   /* 当前会话的 codec,重建时要选回同一 codec 的 renderer */
static unsigned short       g_last_audio_seq = 0;     /* 上个音频包 seqnum,断档检测用(仅 raop 线程访问) */
static bool                 g_have_audio_seq = false;
static std::atomic<bool>    g_video_rebuilding{false};
static std::atomic<bool>    g_video_buffer_overflow{false};
static std::atomic<bool>    g_rebuild_scheduled{false};
static std::atomic<bool>    g_reset_clock_on_rebuild{false};

/* Dead-connection watchdog. A static screen is silent on the video channel
 * for minutes, so silence there proves nothing — but the NTP timing
 * exchange and (when playing) audio never stop on a live connection. After
 * AP_DEAD_NS with zero client traffic, drop the session so the client
 * re-dials promptly instead of the mirror sitting frozen for minutes. */
#define AP_DEAD_NS 15000000000LL
static std::atomic<uint64_t> g_last_activity_ns{0};   /* any client traffic: video, audio, NTP */
static std::atomic<bool> g_mirror_video_started{false};
static std::atomic<bool> g_mirror_video_running{false};

/* Stale-stream watchdog. After a sender-initiated pause/resume the client
 * can resume with its video timeline anchored seconds in the past, then
 * deliver permanently stale frames at realtime pace (observed: constant
 * +3.0s/+4.6s arrival lateness for the rest of the session; audio runs on
 * its own timeline and stays live, so A/V drift apart). No receiver-side
 * adjustment fixes stale content — re-mapping the clock only masks the
 * metric — so after AP_STALE_HOLD_NS of continuous staleness the session
 * is dropped; the client re-dials within ~1s with a fresh timeline. */
#define AP_STALE_FRAME_NS 1500000000LL   /* a frame this late counts stale   */
#define AP_STALE_HOLD_NS  8000000000LL   /* tolerate staleness this long     */
#define AP_MAX_MISMATCH_NS 2000000000LL  /* never ratchet clock offset by >2s */
static std::atomic<int64_t> g_stale_since_ns{0};    /* realtime ns, 0 = fresh */

/* Called from raop_ntp.c after every successful timing exchange — the
 * protocol-level keepalive that still runs while the screen is static. */
extern "C" void airplay_ntp_activity(void) {
    g_last_activity_ns.store(get_local_time());
}

static gboolean dead_conn_watchdog_cb(void *) {
    if (!g_running) return G_SOURCE_REMOVE;
    uint64_t act = g_last_activity_ns.load();
    if (act && g_open_connections > 0
        && (int64_t) (get_local_time() - act) > AP_DEAD_NS) {
        g_last_activity_ns = 0;   /* fire once */
        emit(AP_EV_LOG, "no client traffic for 15s; dropping stalled connection");
        raop_remove_known_connections(g_raop);
        return G_SOURCE_CONTINUE;
    }
    /* NTP can remain healthy after the mirror TCP receive thread has exited.
     * Track that thread explicitly instead of letting the global keepalive
     * hide a permanently frozen video channel. Static screens are unaffected:
     * this checks thread state, not whether new frames keep arriving. */
    if (g_open_connections > 0 && g_mirror_video_started.load()
        && !g_mirror_video_running.load()) {
        g_mirror_video_started = false;  /* fire once until a stream restarts */
        emit(AP_EV_LOG, "mirror video thread stopped; dropping stalled connection");
        raop_remove_known_connections(g_raop);
        return G_SOURCE_CONTINUE;
    }
    if (g_video_buffer_overflow.exchange(false)) {
        emit(AP_EV_LOG, "video rebuild buffer overflow; dropping connection to restore a clean keyframe");
        if (g_open_connections > 0) raop_remove_known_connections(g_raop);
        return G_SOURCE_CONTINUE;
    }
    int64_t stale_since = g_stale_since_ns.load();
    if (stale_since && g_open_connections > 0
        && (int64_t) get_local_time() - stale_since > AP_STALE_HOLD_NS) {
        g_stale_since_ns = 0;     /* fire once */
        emit(AP_EV_LOG, "video stream stale for >8s; forcing reconnect for a fresh timeline");
        raop_remove_known_connections(g_raop);
    }
    return G_SOURCE_CONTINUE;
}

static void start_video_renderer() {
    videoflip_t flips[2] = { NONE, NONE };
    /* mask the sink with a black cover until the first decoded frame arrives:
     * a freshly created osxvideosink can otherwise flash an uninitialized
     * (green) frame at stream start and at every rebuild (rotation) */
    g_video_frames_seen = false;
    if (g_cover_view) {
        dispatch_async(dispatch_get_main_queue(), ^{
            g_cover_view.hidden = NO;
        });
    }
    /* AIRMIRROR_SINK overrides the sink for A/B diagnosis:
     * glimagesink (default, zero-copy GL), caopengllayersink (GL RGBA),
     * osxvideosink (CPU path), fakesink (no rendering, isolates decode) */
    const char *sink = getenv("AIRMIRROR_SINK");
    if (!sink || !*sink) sink = "glimagesink";
    /* qos=false + max-lateness=-1: never drop a frame for being late. Late
     * frames present as fast as they decode, so the mirror fast-forwards
     * through a sender backlog and re-syncs by itself; sink QoS is unusable
     * anyway on this stream (IPPP, no B-frames — decoder-side dropping
     * corrupts the reference chain: observed 49 fps in, 2.5 fps out). */
    const char *decoder = getenv("AIRMIRROR_DECODER");
    if (!decoder || !*decoder) decoder = "avdec_h264 max-threads=1";
    /* avdec outputs system memory, so the converter is always videoconvert
     * (a no-op passthrough for NV12; glcolorconvert only links GLMemory) */
    char sink_options[160];
    if (g_audio_sink_name == "auhal") {
        snprintf(sink_options, sizeof(sink_options),
                 " qos=false max-lateness=-1 render-delay=%llu",
                 au_output_prefill_ns());
    } else {
        snprintf(sink_options, sizeof(sink_options),
                 " qos=false max-lateness=-1");
    }
    video_renderer_init(g_logger, g_server_name.c_str(), flips,
                        "h264parse", /* rtp_pipeline */ "",
                        /* decoder */ decoder,
                        /* converter */ "videoconvert",
                        sink, /* sink options */ sink_options,
                        /* fullscreen */ false, g_video_sync,
                        /* h265 */ true, /* coverart */ false,
                        /* playbin_version */ 3, /* uri */ nullptr);
    if (g_video_view)
        video_renderer_set_window_handle((uintptr_t) g_video_view);
    video_renderer_start();
}

/* Push the packets buffered during a rebuild into the fresh pipeline.
 * Must run after the new pipeline is PLAYING. */
static void flush_pending_video() {
    std::lock_guard<std::mutex> renderer_lk(g_video_renderer_mtx);
    for (;;) {
        std::vector<PendingPacket> pending;
        {
            std::lock_guard<std::mutex> lk(g_video_mtx);
            if (g_pending_video.empty()) {
                /* nothing more will be buffered once the flag is down;
                 * clear it under the lock so cb_video_process cannot race
                 * a final packet into the buffer behind our back */
                g_video_rebuilding.store(false);
                return;
            }
            pending.swap(g_pending_video);
            g_pending_video_bytes = 0;
        }
        /* replay without timestamps: the frames predate the new pipeline's
         * base time; the sink presents them immediately (fast catch-up, no
         * gap in the decode chain) and live frames keep perfect A/V sync */
        for (auto &p : pending) {
            int len = (int) p.data.size();
            int nal = p.nal_count;
            uint64_t pts = p.pts;
            video_renderer_render_buffer_replay(p.data.data(), &len, &nal, &pts);
        }
        char msg[64];
        snprintf(msg, sizeof(msg), "rebuilt video pipeline, replayed %zu buffered packets",
                 pending.size());
        emit(AP_EV_LOG, msg);
    }
}

/* Capture the last presented frame before tearing down its GL layer. Keeping
 * that frame on the existing cover avoids a black/uninitialized gap while the
 * replacement pipeline waits for its first decoded buffer. */
static void release_last_frame_pixels(void *, const void *data, size_t) {
    free((void *) data);
}

static void preserve_last_video_frame() {
    if (!g_video_frames_seen.load() || !g_cover_view) return;
    NSView *cover = g_cover_view;
    int width = 0, height = 0;
    unsigned char *pixels = video_renderer_copy_last_frame_rgba(&width, &height);
    if (!pixels) return;

    CGColorSpaceRef color_space = CGColorSpaceCreateDeviceRGB();
    if (!color_space) {
        free(pixels);
        return;
    }
    size_t size = (size_t) width * (size_t) height * 4;
    CGDataProviderRef provider = CGDataProviderCreateWithData(
        nullptr, pixels, size, release_last_frame_pixels);
    CGImageRef image = provider
        ? CGImageCreate(width, height, 8, 32, (size_t) width * 4, color_space,
                        kCGImageAlphaNoneSkipLast | kCGBitmapByteOrder32Big,
                        provider, nullptr, false, kCGRenderingIntentDefault)
        : nullptr;
    if (provider) CGDataProviderRelease(provider);  /* also frees pixels when done */
    CGColorSpaceRelease(color_space);
    if (!image) return;

    /* Never synchronously wait for the main thread here: airplay_stop() runs
     * on that thread and joins the GLib loop. A synchronous dispatch would
     * deadlock if stop arrived while a rebuild was preserving this frame.
     * Capture this specific cover so a late block cannot target a replacement
     * view, and retain the image until the asynchronous update has run. */
    CGImageRef retained_image = CGImageRetain(image);
    dispatch_async(dispatch_get_main_queue(), ^{
        cover.layer.contentsGravity = kCAGravityResizeAspect;
        cover.layer.contents = (__bridge id) retained_image;
        cover.hidden = NO;
        CGImageRelease(retained_image);
    });
    CGImageRelease(image);
}

/* Stop, destroy and recreate the mirror pipeline, then re-select the codec
 * with the most recent geometry. Must run on the GLib loop thread. */
static void rebuild_video_pipeline() {
    std::lock_guard<std::mutex> renderer_lk(g_video_renderer_mtx);
    preserve_last_video_frame();
    /* step logs: a rebuild that hangs (observed once after a stalled
     * connection) takes the whole GLib loop with it — these show where */
    emit(AP_EV_LOG, "rebuild: stopping renderer");
    video_renderer_stop();
    emit(AP_EV_LOG, "rebuild: destroying renderer");
    video_renderer_destroy();
    emit(AP_EV_LOG, "rebuild: starting renderer");
    start_video_renderer();
    video_geometry_t geom;
    bool have_geom, is_h265;
    {
        std::lock_guard<std::mutex> lk(g_video_mtx);
        geom = g_last_geom;
        have_geom = g_have_geom;
        is_h265 = g_last_is_h265;
    }
    if (have_geom)
        video_renderer_choose_codec_and_size(false, is_h265, &geom);
    emit(AP_EV_LOG, "rebuild: done");
}

/* Re-attach the GStreamer bus watch to the ACTIVE renderer. Must run on the
 * GLib loop thread (all g_video_watch mutations live there).
 * choose_codec destroys the unused renderer instance, so after an h265
 * selection renderer id 0 no longer exists — listening on it aborts
 * (g_assert in video_renderer_listen; crash on iPhone reconnect), and any
 * need-context / caps messages from the real pipeline would be lost. */
static void watch_active_renderer() {
    if (g_video_watch) { g_source_remove(g_video_watch); g_video_watch = 0; }
    int id = video_renderer_active_id();
    if (id < 0) id = 0;      /* codec not chosen yet: both renderers exist */
    if (g_loop)
        g_video_watch = video_renderer_listen(g_loop, id);
}

static gboolean watch_active_renderer_cb(gpointer) {
    watch_active_renderer();
    return G_SOURCE_REMOVE;
}

/* Runs on the GLib loop thread: rebuild the mirror pipeline after a reset. */
static gboolean rebuild_video_cb(gpointer) {
    g_rebuild_scheduled = false;
    if (!g_running) {
        g_video_rebuilding = false;
        return G_SOURCE_REMOVE;
    }
    if (g_video_watch) { g_source_remove(g_video_watch); g_video_watch = 0; }
    rebuild_video_pipeline();
    if (g_reset_clock_on_rebuild.exchange(false)) {
        clock_offset_reset();
        std::lock_guard<std::mutex> lk(g_video_mtx);
        g_pending_video.clear();   /* buffered pts belong to the old clock */
        g_pending_video_bytes = 0;
    }
    watch_active_renderer();
    flush_pending_video();         /* also clears g_video_rebuilding */
    return G_SOURCE_REMOVE;
}

static void request_video_rebuild(bool reset_clock) {
    if (reset_clock) g_reset_clock_on_rebuild = true;
    bool expected = false;
    if (!g_rebuild_scheduled.compare_exchange_strong(expected, true))
        return;                                  /* one already queued */
    if (g_loop) {
        g_idle_add(rebuild_video_cb, nullptr);
    } else {
        g_rebuild_scheduled = false;
    }
}

/* ------------------------------------------------------------ raop cbs */

extern "C" {

static void cb_conn_init(void *cls) {
    (void) cls;
    g_open_connections++;
    g_last_activity_ns = get_local_time();  /* fresh 15s timeout per connection */
    g_mirror_video_started = false;
    g_mirror_video_running = false;
    if (g_open_connections == 1) set_display_sleep_inhibited(true);
    g_stat_frames = 0;
    g_stat_bytes = 0;
    video_renderer_reset_stats();
    /* start each session at full volume: the client drives it down to its
     * own preference right after connecting. Without this, the -30 dB
     * fade-out an iPhone sends on disconnect would persist silently. */
    g_volume = 1.0;
    apply_volume();
}

static void cb_conn_destroy(void *cls) {
    (void) cls;
    if (g_open_connections > 0) g_open_connections--;
    if (g_open_connections == 0) {
        set_display_sleep_inhibited(false);
        g_last_activity_ns = 0;
        clock_offset_reset();
        g_stale_since_ns = 0;
        g_mirror_video_started = false;
        g_mirror_video_running = false;
        g_video_buffer_overflow = false;
        /* 同 audio_start_cb:收敛到 GLib 线程执行,见上方注释 */
        if (g_loop) g_idle_add(audio_stop_cb, nullptr);
        else {
            std::lock_guard<std::mutex> lk(g_audio_renderer_mtx);
            audio_renderer_stop();
            g_audio_active = false;
        }
        emit(AP_EV_DISCONNECTED);
    }
}

static void cb_conn_feedback(void *cls) { (void) cls; }

static void cb_conn_reset(void *cls, int reason) {
    (void) cls;
    emit(AP_EV_ERROR, reason == 1 ? "lost connection with client"
                                  : "connection reset");
    request_video_rebuild(true);
}

static void cb_mirror_video_running(void *cls, bool running) {
    (void) cls;
    g_mirror_video_running = running;
    if (running) {
        g_mirror_video_started = true;
    } else if (g_running && g_mirror_video_started.load()) {
        /* Do not remove connections from this callback: it runs on the mirror
         * thread itself. The GLib watchdog performs the actual teardown. */
        emit(AP_EV_LOG, "mirror video receive thread exited");
    }
}

static void cb_video_reset(void *cls, reset_type_t type) {
    (void) cls;
    switch (type) {
    case RESET_TYPE_NOHOLD:
    case RESET_TYPE_RTP_SHUTDOWN:
        request_video_rebuild(true);
        break;
    default:
        break;
    }
}

static int cb_video_set_codec_and_size(void *cls, video_codec_t codec,
                                       unsigned short width_source, unsigned short height_source,
                                       unsigned short x_offset, unsigned short y_offset,
                                       unsigned short width, unsigned short height) {
    (void) cls;
    video_geometry_t geom;
    geom.width_source = width_source;
    geom.height_source = height_source;
    geom.x_offset = x_offset;
    geom.y_offset = y_offset;
    geom.width = width;
    geom.height = height;
    emit(AP_EV_VIDEO_SIZE, nullptr, (int) width, (int) height);
    bool is_h265 = (codec == VIDEO_CODEC_H265);
    {
        std::lock_guard<std::mutex> lk(g_video_mtx);
        bool codec_changed = g_have_geom && is_h265 != g_last_is_h265;
        if (codec_changed || (g_have_geom && (geom.width != g_last_geom.width ||
                                              geom.height != g_last_geom.height))) {
            /* resolution change (rotation) or codec switch (an h265-only iPhone
             * reconnecting after an h264 session): buffer the incoming packets
             * and rebuild the pipeline around the new stream instead of letting
             * the decoder see a mid-stream SPS change. The next data packet
             * carries the new SPS/PPS + IDR, so the new pipeline starts on a
             * clean keyframe. */
            g_last_geom = geom;
            g_last_is_h265 = is_h265;
            g_video_rebuilding = true;
            char msg[96];
            snprintf(msg, sizeof(msg), "video stream changed to %s %dx%d, rebuilding pipeline",
                     is_h265 ? "h265" : "h264", (int) width, (int) height);
            emit(AP_EV_LOG, msg);
            request_video_rebuild(false);   /* keep the session clock offset */
            return 0;
        }
        bool already = g_have_geom;
        g_last_geom = geom;
        g_last_is_h265 = is_h265;
        g_have_geom = true;
        if (already)
            return 0;                       /* same size again (resume etc.) */
    }
    int rc;
    {
        std::lock_guard<std::mutex> renderer_lk(g_video_renderer_mtx);
        rc = video_renderer_choose_codec_and_size(false, is_h265, &geom);
    }
    /* choose_codec 会销毁未选中的 renderer;把 bus watch 移到活动 renderer 上,
     * 否则 h265 会话的 need-context(窗口句柄)/尺寸变化消息全部丢失 */
    if (rc == 0 && g_loop)
        g_idle_add(watch_active_renderer_cb, nullptr);
    return rc;
}

/* Sender-side backlog (encoder/network can't sustain the load, observed
 * ~330ms up to seconds at high-res 60fps) needs NO receiver-side handling:
 * with sync=true and max-lateness=-1 the sink presents late frames as fast
 * as they decode, so the mirror fast-forwards through a transient backlog
 * at decode speed and re-syncs by itself; a structural encoder lag just
 * plays smoothly with a constant delay. Dropping would only help against
 * unbounded network congestion — which dropping cannot fix anyway (TCP
 * delivers in order regardless) — and every receiver-side dropping scheme
 * tried here failed structurally: sink QoS collapses to the IDR rate (IPPP,
 * no B-frames, dropping corrupts the reference chain), and GOP catch-up
 * starves the decoder when no IDR comes (this stream rarely produces IDRs
 * mid-session — observed: permanent freeze waiting for a fresh IDR). */
static void cb_video_process(void *cls, raop_ntp_t *ntp, video_decode_struct *data) {
    (void) cls; (void) ntp;
    if (!g_running) return;
    /* one packet == one frame on the mirror channel (may hold several NALs);
     * these counters are the actual stream fps/bitrate the UI reports */
    g_stat_frames++;
    g_stat_bytes += data->data_len;
    uint64_t local = data->ntp_time_local ? data->ntp_time_local : get_local_time();
    map_pts(&data->ntp_time_remote, local);
    g_last_activity_ns.store(get_local_time());
    /* feed the staleness watchdog: how far the mapped PTS lags the wall
     * clock. Fresh streams sit ~-85ms (sender paces ahead); a resumed
     * stale timeline pins this at seconds. */
    if ((int64_t) get_local_time() - (int64_t) data->ntp_time_remote > AP_STALE_FRAME_NS) {
        int64_t zero = 0;
        g_stale_since_ns.compare_exchange_strong(zero, (int64_t) get_local_time());
    } else {
        g_stale_since_ns.store(0);
    }
    {
        std::lock_guard<std::mutex> lk(g_video_mtx);
        if (g_video_rebuilding.load()) {
            /* Bound both memory and buffered timeline. Overflowing an IPPP
             * reference chain and then continuing produces corruption or a
             * permanent freeze; drop the session instead so the client returns
             * with SPS/PPS + IDR on a fresh connection. */
            size_t packet_bytes = data->data_len > 0 ? (size_t) data->data_len : 0;
            bool span_exceeded = !g_pending_video.empty()
                && data->ntp_time_remote > g_pending_video.front().pts
                && data->ntp_time_remote - g_pending_video.front().pts
                    > AP_MAX_PENDING_VIDEO_SPAN_NS;
            bool overflow = g_video_buffer_overflow.load()
                || g_pending_video.size() >= 1024
                || g_pending_video_bytes + packet_bytes > AP_MAX_PENDING_VIDEO_BYTES
                || span_exceeded;
            if (overflow) {
                g_video_buffer_overflow = true;  /* watchdog drops the session */
                g_pending_video.clear();
                g_pending_video_bytes = 0;
                return;
            }
            PendingPacket p;
            p.data.assign(data->data, data->data + data->data_len);
            p.nal_count = data->nal_count;
            p.pts = data->ntp_time_remote;
            g_pending_video_bytes += p.data.size();
            g_pending_video.push_back(std::move(p));
            return;
        }
    }
    std::lock_guard<std::mutex> renderer_lk(g_video_renderer_mtx);
    int count = 0;
    uint64_t pts_mismatch = 0;
    do {
        pts_mismatch = video_renderer_render_buffer(data->data, &data->data_len,
                                                    &data->nal_count, &data->ntp_time_remote);
        if (pts_mismatch) {
            if (pts_mismatch > AP_MAX_MISMATCH_NS) {
                /* a frame seconds older than the pipeline base time is not a
                 * startup edge effect — the sender resumed with a stale
                 * timeline. Ratcheting the offset up by that amount would
                 * shift every future frame later by the same amount and
                 * freeze the picture. Present the stale frame untimestamped
                 * instead (decode chain stays intact, fast-forwards through
                 * the stale tail); the staleness watchdog reconnects if the
                 * stream does not return to fresh timestamps. */
                video_renderer_render_buffer_replay(data->data, &data->data_len,
                                                    &data->nal_count, &data->ntp_time_remote);
                return;
            }
            clock_offset_adjust(pts_mismatch);
            data->ntp_time_remote += pts_mismatch;
        }
        count++;
    } while (pts_mismatch && count < 10);
}

static void cb_video_pause(void *cls)  {
    (void) cls;
    std::lock_guard<std::mutex> lk(g_video_renderer_mtx);
    video_renderer_pause();
}
static void cb_video_resume(void *cls) {
    (void) cls;
    std::lock_guard<std::mutex> lk(g_video_renderer_mtx);
    video_renderer_resume();
}
static void cb_video_flush(void *cls)  {
    (void) cls;
    std::lock_guard<std::mutex> lk(g_video_renderer_mtx);
    video_renderer_flush();
}

static void cb_audio_process(void *cls, raop_ntp_t *ntp, audio_decode_struct *data) {
    (void) cls; (void) ntp;
    if (!g_running) return;
    /* 断档检测:seqnum 前跳说明上游刚跳过一批丢包空洞(或发送端重启了音频流,
     * 实测切换视频内容时一次丢 ~130-180 包)。紧随的积压冲刷会把输出环灌满
     * 陈旧音频,留下甩不掉的固定滞后;先清空输出环再推,事故后从 ~0 延迟恢复。
     * 本回调只跑在 raop UDP 线程,两个静态状态无需加锁 */
    unsigned short seq = data->seqnum;
    uint16_t jump = (uint16_t) (seq - g_last_audio_seq);
    bool discontinuity = g_have_audio_seq && jump > 8 && jump < 0x8000;
    if (discontinuity)
        emit(AP_EV_LOG, "audio stream discontinuity, resetting output ring");
    g_last_audio_seq = seq;
    g_have_audio_seq = true;
    uint64_t local = data->ntp_time_local ? data->ntp_time_local : get_local_time();
    map_pts(&data->ntp_time_remote, local);
    g_last_activity_ns.store(get_local_time());
    std::lock_guard<std::mutex> lk(g_audio_renderer_mtx);
    if (discontinuity) audio_renderer_reset_output();
    audio_renderer_render_buffer(data->data, &data->data_len, &data->seqnum,
                                 &data->ntp_time_remote);
}

static void cb_audio_flush(void *cls) {
    (void) cls;
    std::lock_guard<std::mutex> lk(g_audio_renderer_mtx);
    audio_renderer_flush();
}

static double cb_audio_set_client_volume(void *cls) {
    (void) cls;
    /* report current volume back to the client in AirPlay dB */
    double volume = g_volume.load();
    return volume <= 0.0 ? -144.0 : 20.0 * log10(volume);
}

static void cb_audio_set_volume(void *cls, float volume) {
    (void) cls;
    /* AirPlay volume in dB, range [-144 (mute), 0 (max)]. Map dB -> linear
     * directly: -30 dB is quiet (0.0316), NOT silence. (iPhone pushes -30 dB
     * as a fade-out when it stops mirroring; treating that as mute left the
     * pipeline silent forever after a disconnect/reconnect.) */
    if (volume <= -144.0f) {
        g_volume = 0.0;
    } else {
        if (volume < -30.0f) volume = -30.0f;
        if (volume > 0.0f)   volume = 0.0f;
        g_volume = pow(10.0, (double) volume / 20.0);
    }
    apply_volume();
}

static void cb_audio_get_format(void *cls, unsigned char *ct, unsigned short *spf,
                                bool *usingScreen, bool *isMedia, uint64_t *audioFormat) {
    (void) cls; (void) spf; (void) usingScreen; (void) isMedia; (void) audioFormat;
    g_audio_ct = *ct;
    /* AIRMIRROR_AUDIO=off: 不起音频管线,用于在问题机器上二分定位
     * (音频会话照常建立,只是不解码不播放) */
    static const bool audio_off = [] {
        const char *e = getenv("AIRMIRROR_AUDIO");
        return e && !strcmp(e, "off");
    }();
    if (audio_off) {
        emit(AP_EV_LOG, "audio renderer disabled (AIRMIRROR_AUDIO=off)");
        return;
    }
    /* 收敛到 GLib 线程启动(见 default_output_changed_cb 上方的注释):
     * 本回调跑在 raop 网络线程,不能直接碰音频管线 */
    if (g_loop) {
        g_idle_add(audio_start_cb, nullptr);
        return;
    }
    std::lock_guard<std::mutex> lk(g_audio_renderer_mtx);
    audio_renderer_start(ct);
    g_audio_active = true;
    /* re-assert volume on the (re)started pipeline: audio_renderer_set_volume
     * is a no-op while no renderer is active, and a previous session's
     * fade-out leaves the volume element at ~0 */
    apply_volume_locked();
}

static void cb_report_client_request(void *cls, char *deviceid, char *model,
                                     char *name, bool *admit) {
    (void) cls; (void) deviceid;
    *admit = true;
    video_renderer_set_device_model(model, name);
    emit(AP_EV_CONNECTED, name);
}

static void cb_register_client(void *cls, const char *device_id,
                               const char *pk_str, const char *name) {
    (void) cls; (void) device_id; (void) pk_str; (void) name;
}

static bool cb_check_register(void *cls, const char *pk_str) {
    (void) cls; (void) pk_str;
    return true;
}

static const char *cb_passwd(void *cls, int *len) {
    (void) cls;
    /* RFC2617 digest auth against the configured password. The returned
     * pointer must stay valid after return — hand out a thread-local copy
     * (this callback runs on a raop handler thread while the UI thread may
     * be writing g_password). len = 0 disables access control. */
    static thread_local std::string copy;
    {
        std::lock_guard<std::mutex> lk(g_password_mtx);
        copy = g_password;
    }
    if (copy.empty()) {
        *len = 0;
        return nullptr;
    }
    *len = (int) copy.size();
    return copy.c_str();
}

static void cb_display_pin(void *cls, char *pin) {
    (void) cls;
    emit(AP_EV_LOG, pin);
}

/* negotiated frame size from the pipeline (also fires on rotation) */
static void on_video_caps(int width, int height, void *ctx) {
    (void) ctx;
    emit(AP_EV_VIDEO_SIZE, nullptr, width, height);
}

/* first buffer reached the sink after a pipeline (re)start: uncover video */
static void on_first_video_frame(void *ctx) {
    (void) ctx;
    g_video_frames_seen = true;
    dispatch_async(dispatch_get_main_queue(), ^{
        g_cover_view.hidden = YES;
        g_cover_view.layer.contents = nil;  /* release the retained rebuild frame */
    });
}

/* ---------------------------------------------------- GLib loop thread */

static void loop_thread_fn() {
    guint dead_watch = g_timeout_add(1000, dead_conn_watchdog_cb, nullptr);
    while (g_running) {
        g_loop = g_main_loop_new(nullptr, FALSE);
        /* The active codec may be H265; renderer 0 may already have been
         * destroyed. Reattach to the actual active renderer on every loop. */
        watch_active_renderer();
        g_audio_watch0 = audio_renderer_listen(g_loop, 0);
        g_audio_watch1 = audio_renderer_listen(g_loop, 1);
        g_main_loop_run(g_loop);   /* returns on pipeline error or stop */

        bool audio_failed = audio_renderer_take_error();
        bool video_failed = video_renderer_take_error();
        if (g_video_watch)  { g_source_remove(g_video_watch);  g_video_watch = 0; }
        if (g_audio_watch0) { g_source_remove(g_audio_watch0); g_audio_watch0 = 0; }
        if (g_audio_watch1) { g_source_remove(g_audio_watch1); g_audio_watch1 = 0; }
        g_main_loop_unref(g_loop);
        g_loop = nullptr;

        if (g_running) {
            /* Rebuild only the pipeline that failed. In particular, an audio
             * error must not leave the audio renderer in READY while the old
             * recovery path rebuilds only video. If an older/custom watch did
             * not latch a type, retain the previous video-recovery fallback. */
            if (!audio_failed && !video_failed) video_failed = true;

            /* 退避:若重建后管线又立刻报错,全速重建会风暴式消耗线程/fd/GL
             * 上下文,在内核或驱动状态不佳的机器上足以拖垮整机。 */
            static int64_t last_rebuild_ns = 0;
            int64_t now = get_local_time();
            if (last_rebuild_ns && now - last_rebuild_ns < 10 * 1000000000LL /* 10s */) {
                emit(AP_EV_LOG, "pipeline reset too soon; backing off 1s");
                g_usleep(G_USEC_PER_SEC);
            }
            last_rebuild_ns = get_local_time();

            if (audio_failed) {
                emit(AP_EV_ERROR, "audio pipeline reset");
                rebuild_audio_renderer();
            }
            if (video_failed) {
                emit(AP_EV_ERROR, "video pipeline reset");
                rebuild_video_pipeline();
                clock_offset_reset();
            }
        }
    }
    g_source_remove(dead_watch);
}

} /* extern "C" */

/* ----------------------------------------------------------- public API */

/*
 * Advertise a SQUARE canvas capped at 2560px per edge, plus 60 fps.
 *
 * The client picks the largest stream that fits the advertised canvas while
 * keeping its own aspect ratio, and happily scales beyond its panel's native
 * resolution to fill a bigger one (observed: a 2556x1179 iPhone landscape
 * screen became a 3024x1398 stream on a 3024-wide display — 40% pure
 * upscaled pixels, wasted encoder throughput and bandwidth, and the sender
 * fell behind by ~330ms). A square canvas sized to the iPhone panel's long
 * edge (2556; Pro Max 2796) makes BOTH orientations stream at native
 * resolution: nothing upscaled (no waste), nothing downscaled (full detail).
 * Rendering adapts to the actual stream size either way.
 */
#define AP_MAX_ADVERTISED_DIM 2560

static void advertise_display(raop_t *raop) {
    NSScreen *screen = nil;
    if (g_video_view) {
        NSView *view = (NSView *) g_video_view;
        screen = view.window.screen;
    }
    if (!screen) screen = [NSScreen mainScreen];

    int edge = AP_MAX_ADVERTISED_DIM;
    if (screen) {
        CGFloat scale = screen.backingScaleFactor;
        NSSize pts = screen.frame.size;
        int longest = (int) lround(MAX(pts.width, pts.height) * scale);
        if (longest < edge) edge = longest;
    }
    raop_set_plist(raop, "width", edge);
    raop_set_plist(raop, "height", edge);
    raop_set_plist(raop, "maxFPS", 60);
    raop_set_plist(raop, "refreshRate", 60);
    char msg[96];
    snprintf(msg, sizeof(msg), "advertising display %dx%d @60fps", edge, edge);
    emit(AP_EV_LOG, msg);
}


extern "C" int airplay_start(const char *server_name, ap_event_cb cb, void *ctx) {
    if (g_running.exchange(true))
        return -1;

    g_event_cb = cb;
    g_event_ctx = ctx;
    g_server_name = (server_name && *server_name) ? server_name : "AirMirror";

    /* GStreamer plugins are dlopen'd at runtime, so otool sees none of them:
     * release bundles carry their own set in Contents/Frameworks/gstreamer
     * (see native/bundle_deps.sh) — point GStreamer there. Development runs
     * (no bundled plugins) fall back to the system/Homebrew installation.
     * Explicit user-set env vars always win (A/B diagnosis). */
    @autoreleasepool {
        NSString *gst = [NSBundle.mainBundle.privateFrameworksPath
                             stringByAppendingPathComponent:@"gstreamer"];
        if ([NSFileManager.defaultManager fileExistsAtPath:gst]) {
            if (!getenv("GST_PLUGIN_PATH"))
                setenv("GST_PLUGIN_PATH", gst.fileSystemRepresentation, 1);
            if (!getenv("GST_PLUGIN_SCANNER")) {
                NSString *scanner = [gst stringByAppendingPathComponent:@"gst-plugin-scanner"];
                setenv("GST_PLUGIN_SCANNER", scanner.fileSystemRepresentation, 1);
            }
            /* 只用包内插件:系统装了 GStreamer 时,默认系统插件路径会把
             * Homebrew 的插件也扫进来,其绝对路径依赖再拖入第二份
             * libgstreamer/glib,ObjC 类与 GType 双注册直接崩 */
            if (!getenv("GST_PLUGIN_SYSTEM_PATH"))
                setenv("GST_PLUGIN_SYSTEM_PATH", "", 1);
            if (!getenv("GST_PLUGIN_SYSTEM_PATH_1_0"))
                setenv("GST_PLUGIN_SYSTEM_PATH_1_0", "", 1);
        }
    }

    if (!gstreamer_init()) {
        emit(AP_EV_ERROR, "GStreamer initialization failed (missing plugins?)");
        g_running = false;
        return -2;
    }

    g_logger = logger_init();
    logger_set_level(g_logger, LOGGER_DEBUG);   /* AirMirror: verbose while diagnosing */
    logger_set_callback(g_logger, bridge_log_callback, nullptr);

    /* AIRMIRROR_AUDIO_SINK 覆盖音频 sink;默认 "auhal" = 自研 AUHAL 输出
     * (osxaudiosink 在带病 CoreAudio 栈的机器上会触发整机复位,见
     * audio_renderer.c 的 auhal 分支注释)。诊断时可设回 osxaudiosink */
    const char *asink = getenv("AIRMIRROR_AUDIO_SINK");
    if (!asink || !*asink) asink = "auhal";
    g_audio_sink_name = asink;
    audio_renderer_init(g_logger, g_audio_sink_name.c_str(), &g_audio_sync, &g_video_sync, "");
    video_renderer_set_caps_callback(on_video_caps, nullptr);
    video_renderer_set_first_frame_callback(on_first_video_frame, nullptr);
    start_video_renderer();
    video_renderer_reset_stats();

    AudioObjectAddPropertyListener(kAudioObjectSystemObject, &kDefaultOutputAddr,
                                   default_output_changed_cb, nullptr);

    /* persistent device identity + pairing key */
    std::string mac = load_or_create_mac();
    std::string dir = config_dir();
    std::string keyfile = dir + "/airplay.pem";
    std::vector<char> hw_addr = parse_hw_addr(mac);

    /* service discovery via Apple Bonjour (dns_sd) */
    int dnssd_error = 0;
    g_dnssd = dnssd_init(g_server_name.c_str(), (int) g_server_name.length(),
                         hw_addr.data(), (int) hw_addr.size(), /* pin_pw */ 0,
                         &dnssd_error);
    if (!g_dnssd || dnssd_error) {
        emit(AP_EV_ERROR, "failed to initialize Bonjour service discovery");
        airplay_stop();
        return -3;
    }

    /* advertised feature set (uxplay defaults, HLS off)
     * bit 27 ("supports legacy pairing") OFF: 开启时 iOS 会在发起 TCP 连接前
     * 静默执行传统配对准备,固定多等 ~5s(UxPlay 上游 issue #176;本机抓包
     * 实测全接口静默 5.0s 后才发 SYN)。配对的 ecdh 哈希在 raop_handlers.h
     * 已按上游 d38f869 做成可选(无 /pair-setup 时不做),关闭是安全的。 */
    static const int8_t features[32] = {
        0, 1, 1, 0, 0, 1, 1, 1,   /*  0-7 : mirroring, photos, slideshow ...  */
        0, 1, 1, 1, 1, 1, 1, 1,   /*  8-15: audio, FairPlay, metadata ...     */
        1, 1, 1, 1, 1, 1, 1, 0,   /* 16-23: audio formats, auth ...           */
        0, 1, 0, 0, 1, 0, 1, 0    /* 24-31: bit27 OFF(快连), RAOP support    */
    };
    for (int i = 0; i < 32; i++)
        dnssd_set_airplay_features(g_dnssd, i, features[i]);
    /* bit 42 (SupportsScreenMultiCodec) ON: 允许客户端协商 h265/HEVC。
     * 部分新 iPhone 只发 h265;此位 OFF 时客户端发来空载荷的 0x01 包,
     * raop_rtp_mirror 直接判定 unsupported_codec 断开,投屏永远失败
     * (实测:AirPlay/670.6.2 的 iPhone)。renderer 侧已注册 h265 管线
     * (h265parse + avdec_h265,gst-libav/videoparsersbad 均已打包)。 */
    dnssd_set_airplay_features(g_dnssd, 42, 1);

    /* RAOP / AirPlay server */
    raop_callbacks_t cbs;
    memset(&cbs, 0, sizeof(cbs));
    cbs.cls = nullptr;
    cbs.conn_init = cb_conn_init;
    cbs.conn_destroy = cb_conn_destroy;
    cbs.conn_feedback = cb_conn_feedback;
    cbs.conn_reset = cb_conn_reset;
    cbs.mirror_video_running = cb_mirror_video_running;
    cbs.video_reset = cb_video_reset;
    cbs.video_set_codec_and_size = cb_video_set_codec_and_size;
    cbs.video_process = cb_video_process;
    cbs.video_pause = cb_video_pause;
    cbs.video_resume = cb_video_resume;
    cbs.video_flush = cb_video_flush;
    cbs.audio_process = cb_audio_process;
    cbs.audio_flush = cb_audio_flush;
    cbs.audio_set_client_volume = cb_audio_set_client_volume;
    cbs.audio_set_volume = cb_audio_set_volume;
    cbs.audio_get_format = cb_audio_get_format;
    cbs.report_client_request = cb_report_client_request;
    cbs.register_client = cb_register_client;
    cbs.check_register = cb_check_register;
    cbs.passwd = cb_passwd;
    cbs.display_pin = cb_display_pin;

    g_raop = raop_init(&cbs);
    if (!g_raop) {
        emit(AP_EV_ERROR, "raop_init failed");
        airplay_stop();
        return -4;
    }
    raop_set_log_callback(g_raop, bridge_log_callback, nullptr);
    raop_set_log_level(g_raop, LOGGER_INFO);

    if (raop_init2(g_raop, /* nohold */ 0, mac.c_str(), keyfile.c_str())) {
        emit(AP_EV_ERROR, "raop_init2 failed");
        airplay_stop();
        return -5;
    }

    advertise_display(g_raop);

    unsigned short tcp[3] = {0, 0, 0};   /* 0 = dynamically assigned */
    unsigned short udp[3] = {0, 0, 0};
    raop_set_tcp_ports(g_raop, tcp);
    raop_set_udp_ports(g_raop, udp);

    unsigned short raop_port = raop_get_port(g_raop);
    raop_start_httpd(g_raop, &raop_port);
    raop_set_port(g_raop, raop_port);
    raop_set_dnssd(g_raop, g_dnssd);

    if (dnssd_register_raop(g_dnssd, raop_port) ||
        dnssd_register_airplay(g_dnssd, raop_port)) {
        emit(AP_EV_ERROR, "Bonjour service registration failed "
                          "(check Local Network permission)");
        airplay_stop();
        return -6;
    }

    g_loop_thread = std::thread(loop_thread_fn);
    emit(AP_EV_WAITING);
    return 0;
}

extern "C" void airplay_stop(void) {
    if (!g_running.exchange(false))
        return;

    if (g_loop) g_main_loop_quit(g_loop);
    if (g_loop_thread.joinable()) g_loop_thread.join();

    if (g_dnssd) {
        dnssd_unregister_raop(g_dnssd);
        dnssd_unregister_airplay(g_dnssd);
        dnssd_destroy(g_dnssd);
        g_dnssd = nullptr;
    }
    if (g_raop) {
        raop_destroy(g_raop);
        g_raop = nullptr;
    }

    {
        std::lock_guard<std::mutex> lk(g_audio_renderer_mtx);
        audio_renderer_stop();
        audio_renderer_destroy();
    }
    {
        std::lock_guard<std::mutex> lk(g_video_renderer_mtx);
        video_renderer_stop();
        video_renderer_destroy();
    }
    g_audio_active = false;
    g_audio_ct = 0;

    AudioObjectRemovePropertyListener(kAudioObjectSystemObject, &kDefaultOutputAddr,
                                      default_output_changed_cb, nullptr);

    if (g_logger) {
        logger_destroy(g_logger);
        g_logger = nullptr;
    }
    g_open_connections = 0;
    clock_offset_reset();
    g_last_activity_ns = 0;
    g_mirror_video_started = false;
    g_mirror_video_running = false;
    g_stat_frames = 0;
    g_stat_bytes = 0;
    g_video_rebuilding = false;
    g_video_buffer_overflow = false;
    g_rebuild_scheduled = false;
    g_reset_clock_on_rebuild = false;
    g_video_frames_seen = false;
    g_have_audio_seq = false;
    {
        std::lock_guard<std::mutex> lk(g_video_mtx);
        g_pending_video.clear();
        g_pending_video_bytes = 0;
        g_have_geom = false;
        g_last_is_h265 = false;
    }
    set_display_sleep_inhibited(false);
    emit(AP_EV_STOPPED);
}

/* ------------------------------------------------------------- NSView */

/*
 * Video host view that ignores all mouse input: hitTest: returns nil so
 * events fall through to the views underneath. (The view now sits BELOW
 * Avalonia's view in the window hierarchy, so input already goes to Avalonia
 * first — the override is kept as a safety net.)
 */
@interface APPassthroughVideoView : NSView
@end
@implementation APPassthroughVideoView
- (NSView *)hitTest:(NSPoint)point { (void)point; return nil; }
@end

/* Main thread only. */
static NSView *make_video_view() {
    NSView *view = [[APPassthroughVideoView alloc] initWithFrame:NSZeroRect];
    view.wantsLayer = YES;
    view.layer.backgroundColor = NSColor.blackColor.CGColor;
    /* black cover above the sink's GL layer (zPosition wins over sublayer
     * add-order); shown while a pipeline (re)starts so the sink's initial
     * uninitialized frame is never visible, hidden on the first real frame.
     * Lives inside the passthrough view, so it cannot block mouse input.
     * Starts visible: the idle view is black anyway. */
    NSView *cover = [[NSView alloc] initWithFrame:view.bounds];
    cover.wantsLayer = YES;
    cover.layer.backgroundColor = NSColor.blackColor.CGColor;
    cover.layer.zPosition = 1000;
    cover.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    cover.hidden = g_video_frames_seen;
    [view addSubview:cover];
    g_cover_view = cover;   /* retained by the superview */
    return view;
}

/*
 * Avalonia draws its entire UI — including the floating chrome — into the
 * window's contentView (AutoFitContentView, with AvnView inside), and any
 * NSView added above it (e.g. via NativeControlHost) always covers that
 * chrome: native views win z-order against the view's own rendered content.
 * So instead the contentView is swapped for a plain container: the video view
 * sits at the BOTTOM (its black layer doubles as the window backdrop;
 * glimagesink letterboxes inside it), AutoFitContentView goes back on top,
 * and the window is transparent (TransparencyLevelHint="Transparent") so the
 * video shows through wherever Avalonia doesn't paint.
 */
/*
 * Chrome fixes for the transparent window, applied at attach and re-asserted
 * via airplay_window_chrome_fixup after fullscreen exit (macOS / Avalonia
 * re-applies the transparency mode and title bar state on the way out):
 *
 * 1. Hide Avalonia's own title bar backdrop inside AutoFitContentView
 *    (_titleBarMaterial: a 28pt NSVisualEffectView, _titleBarUnderline: an
 *    NSBox separator). With an opaque Avalonia background they were never
 *    visible; now that Avalonia renders with alpha they show through the
 *    transparent top area as a gray band. Avalonia only re-shows them for
 *    the OSXThickTitleBar chrome hint, which this app never uses.
 * 2. Flip the window back to opaque black. Avalonia made it non-opaque for
 *    TransparencyLevelHint="Transparent", and a non-opaque window makes
 *    AppKit draw the system title bar material above the contentView when
 *    the window is key (titlebarAppearsTransparent is ignored there). The
 *    video view fills the whole content area, so nothing ever needs to show
 *    through to the desktop.
 */
static void apply_chrome_fixes(NSWindow *win) {
    /* win.contentView is our container; Avalonia's view is the top subview */
    for (NSView *s in win.contentView.subviews.lastObject.subviews) {
        if ([s isKindOfClass:NSVisualEffectView.class] && s.frame.size.height <= 64)
            s.hidden = YES;
        else if ([s isKindOfClass:NSBox.class])
            s.hidden = YES;
    }
    win.opaque = YES;
    win.backgroundColor = NSColor.blackColor;
}

/* Main thread. */
extern "C" void airplay_window_chrome_fixup(void *window_ptr) {
    apply_chrome_fixes((NSWindow *) window_ptr);
}

extern "C" void *airplay_attach_video_view(void *window_ptr) {
    __block NSView *video = nil;
    void (^attach)(void) = ^{
        NSWindow *win = (NSWindow *) window_ptr;
        NSView *avn = win.contentView;
        video = make_video_view();
        NSView *container = [[NSView alloc] initWithFrame:avn.frame];
        container.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        win.contentView = container;   /* detaches avn */
        video.frame = container.bounds;
        video.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        [container addSubview:video];
        avn.frame = container.bounds;
        avn.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        [container addSubview:avn];
        [win makeFirstResponder:avn];    /* re-adding resigns first responder */
        apply_chrome_fixes(win);
    };
    if ([NSThread isMainThread])
        attach();
    else
        dispatch_sync(dispatch_get_main_queue(), attach);
    g_video_view = (void *) CFBridgingRetain(video);
    video_renderer_set_window_handle((uintptr_t) video);
    return g_video_view;
}

extern "C" void airplay_detach_video_view(void *ptr) {
    if (!ptr) return;
    g_cover_view = nil;
    g_video_view = nullptr;
    video_renderer_set_window_handle(0);
    void (^detach)(void) = ^{
        NSView *video = (NSView *) CFBridgingRelease(ptr);
        [video removeFromSuperview];
        /* the container stays as contentView with Avalonia's view inside;
         * ARC releases video at end of scope */
    };
    if ([NSThread isMainThread])
        detach();
    else
        dispatch_async(dispatch_get_main_queue(), detach);
}

/* App-side gain multiplier (0 .. 3), applied on top of the client volume. */
extern "C" void airplay_set_volume(double gain) {
    if (gain < 0.0) gain = 0.0;
    if (gain > 3.0) gain = 3.0;
    g_user_gain = gain;
    apply_volume();
}

/* ------------------------------------------------------------- about */

extern "C" void airplay_show_about(void) {
    void (^show)(void) = ^{
        @autoreleasepool {
            /* Use the packaged product icon rather than the framework/default icon. */
            NSString *path = [NSBundle.mainBundle pathForResource:@"AppIcon" ofType:@"icns"];
            NSImage *icon = path ? [[NSImage alloc] initWithContentsOfFile:path] : nil;
            if (icon) NSApplication.sharedApplication.applicationIconImage = icon;
            [NSApplication.sharedApplication orderFrontStandardAboutPanel:nil];
        }
    };
    if ([NSThread isMainThread]) show();
    else dispatch_async(dispatch_get_main_queue(), show);
}

/* ------------------------------------------------------------- cursor */

extern "C" void airplay_hide_cursor_until_move(void) {
    dispatch_async(dispatch_get_main_queue(), ^{
        [NSCursor setHiddenUntilMouseMoves:YES];
    });
}

/* ----------------------------------------------------------- password */

extern "C" void airplay_set_password(const char *password) {
    std::lock_guard<std::mutex> lk(g_password_mtx);
    g_password = password ? password : "";
}

/* -------------------------------------------------------------- stats */

extern "C" void airplay_get_stats(unsigned long long *frames,
                                  unsigned long long *bytes) {
    if (frames) *frames = g_stat_frames.load();
    if (bytes)  *bytes  = g_stat_bytes.load();
}

extern "C" void airplay_get_video_stats(unsigned long long *decoded_frames,
                                        unsigned long long *rendered_frames) {
    video_renderer_get_stats(decoded_frames, rendered_frames);
}

/* ------------------------------------------------------- notification */

/* UNUserNotificationCenter.currentNotificationCenter THROWS
 * (NSInternalInconsistencyException "bundleProxyForCurrentProcess is nil")
 * when the process isn't launched from an .app bundle — e.g. dotnet run in
 * development. Gate on bundleIdentifier and never touch the API otherwise. */
static BOOL g_notif_available = NO;
static BOOL g_notif_checked = NO;
static BOOL g_notif_auth_requested = NO;

extern "C" void airplay_show_notification(const char *title, const char *body) {
    @autoreleasepool {
        if (!g_notif_checked) {
            g_notif_checked = YES;
            g_notif_available = NSBundle.mainBundle.bundleIdentifier != nil;
            if (!g_notif_available)
                emit(AP_EV_LOG, "notifications unavailable outside an .app bundle, skipping");
        }
        if (!g_notif_available) return;
        @try {
            NSString *t = (title && *title) ? @(title) : @"AirMirror";
            NSString *b = (body && *body)   ? @(body)  : @"";
            UNUserNotificationCenter *center = [UNUserNotificationCenter currentNotificationCenter];
            if (!g_notif_auth_requested) {
                g_notif_auth_requested = YES;
                [center requestAuthorizationWithOptions:UNAuthorizationOptionAlert
                                      completionHandler:^(BOOL granted, NSError *) {
                    if (!granted)
                        emit(AP_EV_LOG, "notification permission denied "
                                        "(System Settings > Notifications)");
                }];
            }
            UNMutableNotificationContent *content = [UNMutableNotificationContent new];
            content.title = t;
            content.body = b;
            UNNotificationRequest *req =
                [UNNotificationRequest requestWithIdentifier:[NSUUID UUID].UUIDString
                                                     content:content trigger:nil];
            [center addNotificationRequest:req withCompletionHandler:^(NSError *err) {
                if (err)
                    emit(AP_EV_LOG, "notification failed to post");
            }];
        } @catch (NSException *) {
            emit(AP_EV_LOG, "notification failed (UserNotifications exception)");
        }
    }
}

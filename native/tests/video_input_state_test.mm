/* Focused bridge-state regression tests: mirror-thread liveness is tracked
 * independently of NTP, and rebuild buffering fails cleanly instead of
 * silently dropping an arbitrary tail of the encoded reference chain. */
#include "../airplay_bridge.mm"

int main() {
    g_running = true;
    cb_mirror_video_running(nullptr, true);
    if (!g_mirror_video_started || !g_mirror_video_running) {
        fprintf(stderr, "FAIL: mirror thread start was not tracked\n");
        return 1;
    }
    cb_mirror_video_running(nullptr, false);
    if (!g_mirror_video_started || g_mirror_video_running) {
        fprintf(stderr, "FAIL: mirror thread exit was not latched for the watchdog\n");
        return 1;
    }

    g_video_rebuilding = true;
    g_video_buffer_overflow = false;
    {
        std::lock_guard<std::mutex> lk(g_video_mtx);
        g_pending_video.clear();
        g_pending_video_bytes = 0;
    }

    unsigned char packet[4] = {0, 0, 0, 1};
    uint64_t remote = get_local_time();
    for (int i = 0; i <= 1024; i++) {
        video_decode_struct data = {};
        data.data = packet;
        data.data_len = sizeof(packet);
        data.nal_count = 1;
        data.ntp_time_remote = remote + (uint64_t) i * 1000000ULL;
        data.ntp_time_local = get_local_time();
        cb_video_process(nullptr, nullptr, &data);
    }

    std::lock_guard<std::mutex> lk(g_video_mtx);
    if (!g_video_buffer_overflow || !g_pending_video.empty()
        || g_pending_video_bytes != 0) {
        fprintf(stderr, "FAIL: rebuild buffer overflow did not enter clean reconnect state\n");
        return 1;
    }

    g_video_rebuilding = false;
    g_mirror_video_started = false;
    g_running = false;
    return 0;
}

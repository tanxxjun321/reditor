/* au_output.h — 最小 AUHAL 音频输出,替代 GStreamer osxaudiosink */
#ifndef AU_OUTPUT_H
#define AU_OUTPUT_H

#ifdef __cplusplus
extern "C" {
#endif

/* 创建并初始化 AUHAL(幂等);0 = 成功。
 * 注意:HALOutput 绑定的是创建那一刻的默认输出设备,不跟随系统默认设备
 * 变化——默认设备变化时须 destroy 后重新 start 才能绑到新设备 */
int  au_output_init(void);
int  au_output_start(void);  /* 开始播放(幂等);0 = 成功 */
void au_output_stop(void);   /* 停止并清空缓冲 */
/* 清空环形缓冲(不停止 AU)。用于流出现断档(丢包跳洞/流重启)后丢弃陈旧
 * 音频:否则事故冲入的积压会让输出残留 ~0.5s 的固定滞后,迟迟无法恢复 */
void au_output_reset(void);
void au_output_destroy(void);
/* 写入 44100Hz 立体声 interleaved float32;生产者任意线程(GStreamer 流线程) */
void au_output_write(const float *interleaved, int frames);
/* Startup/rebuffering target. The video sink uses the same render delay in
 * AUHAL mode so smoothing network jitter does not introduce A/V offset. */
unsigned long long au_output_prefill_ns(void);
/* Cumulative output health counters since the last start. */
void au_output_get_stats(unsigned long long *underruns,
                         unsigned long long *underrun_frames,
                         unsigned long long *overruns,
                         unsigned long long *dropped_frames,
                         unsigned long long *resets,
                         unsigned *buffered_frames);

#ifdef __cplusplus
}
#endif
#endif

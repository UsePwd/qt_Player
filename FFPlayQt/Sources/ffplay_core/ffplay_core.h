#pragma once

/*
 * ffplay 内核：由 FFmpeg 自带的 ffplay.c 移植而来。
 * 保留 ffplay 的核心部分：读线程、解码线程、包队列与帧队列、时钟与音视频同步、跳转。
 * 去掉 SDL 之后，显示和声音改为两个出口：
 *   - 画面：界面线程周期性调用 ffplay_core_grab_video()（对应原来的 video_refresh）
 *   - 声音：音频输出线程调用 ffplay_core_audio_pull()（对应原来的 SDL 音频回调）
 *
 * 每个实例相互独立，互不共享任何全局状态，一个画面格对应一个实例。
 */

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#include "libavutil/frame.h"
#include "libavutil/rational.h"

typedef struct FFPlayCore FFPlayCore;

/* 音视频同步基准 */
enum {
    FFPLAY_SYNC_AUDIO_MASTER,       /* 以音频为准（默认） */
    FFPLAY_SYNC_VIDEO_MASTER,       /* 以视频为准 */
    FFPLAY_SYNC_EXTERNAL_CLOCK,     /* 以外部时钟为准 */
};

/* 建议 int 位图刷新周期（毫秒），与 ffplay 的 REFRESH_RATE 一致 */
#define FFPLAY_REFRESH_INTERVAL_MS 10

/* 播放器状态，通过 on_state 回调通知调用方 */
enum FFPlayState {
    FFPLAY_STATE_CONNECTING,    /* 正在建立连接（第一次打开，或者刷新之后） */
    FFPLAY_STATE_PLAYING,       /* 已经连上，解码线程已经开始工作 */
    FFPLAY_STATE_RECONNECTING,  /* 连接失败或者中途断线，正在进行重连；attempt 为第几次重连，从 1 开始 */
    FFPLAY_STATE_ERROR,         /* 重连次数已用完，内核已经放弃，之后不再输出数据 */
};

/*
 * 内核回调。除 audio_open 返回值外，内核不关心回调的返回值。
 * 所有回调都在内核线程里执行，不能直接操作界面对象。
 */
typedef struct FFPlayCoreCallbacks {
    void *opaque;

    /*
     * 音频输出参数已确定（16 位有符号整型 PCM，交错存储），需要调用方打开音频设备。
     * 返回 0 表示成功，负值表示放弃音频，内核将按无声继续播放。
     */
    int (*audio_open)(void *opaque, int sample_rate, int channels);

    /* 播放器状态发生变化，state 取值为 FFPLAY_STATE_xxx，含义见上 */
    void (*on_state)(void *opaque, int state, int attempt);

    /* 媒体已打开，时长等信息可以读取；每次重连成功后都会再次调用 */
    void (*on_ready)(void *opaque);

    /* 已经播放到结尾（没有设置循环时）；跳转后会重新播放并再次通知 */
    void (*on_eof)(void *opaque);

    /* 重连次数已用完或者发生了无法恢复的错误，之后内核不再输出数据 */
    void (*on_error)(void *opaque, const char *message);
} FFPlayCoreCallbacks;

/*
 * 设置自动重连：连不上或者播放中途断线时，最多重连 max_attempts 次，每次间隔 interval_ms 毫秒。
 * max_attempts 为 0 表示不自动重连，打开失败立即报告错误。
 * 连接成功并收到数据之后，剩余的重连次数会恢复为 max_attempts。
 * 默认值为 3 次、1000 毫秒。应当在 ffplay_core_create 之后立即调用。
 */
void ffplay_core_set_reconnect(FFPlayCore *core, int max_attempts, int interval_ms);

/*
 * 打开源并立即开始播放。
 *
 * format_options 是传给 libavformat 的附加参数，形如 "rtsp_transport=tcp"，可以为 NULL。
 * 失败时返回 NULL。
 */
FFPlayCore *ffplay_core_create(const char *url, const char *format_options,
                               const FFPlayCoreCallbacks *callbacks);

/* 关闭源并等待所有内核线程退出，之后指针不再可用 */
void ffplay_core_destroy(FFPlayCore *core);

/* 暂停或继续 */
void ffplay_core_set_paused(FFPlayCore *core, int paused);
int ffplay_core_is_paused(const FFPlayCore *core);

/* 跳转到以微秒为单位的位置 */
void ffplay_core_seek(FFPlayCore *core, int64_t position_us);

/* 音量取值 0 到 100 */
void ffplay_core_set_volume(FFPlayCore *core, int volume);
void ffplay_core_set_muted(FFPlayCore *core, int muted);
int ffplay_core_is_muted(const FFPlayCore *core);

/* 循环次数：0 表示不循环，小于 0 表示一直循环，1 表示再循环一次 */
void ffplay_core_set_loop(FFPlayCore *core, int loop);

/*
 * 播放倍速，只用于录像和本地文件。1.0 为正常速度，2.0 表示两倍速，0.5 表示半速。
 * 超出 FFPLAY_SPEED_MIN 到 FFPLAY_SPEED_MAX 的值会被截断到边界。
 * 画面和声音一起变速，音调保持不变。直播流不要设置。打开新的源之后倍速恢复为 1.0。
 */
#define FFPLAY_SPEED_MIN 0.1
#define FFPLAY_SPEED_MAX 4.0
void ffplay_core_set_playback_speed(FFPlayCore *core, double speed);
double ffplay_core_get_playback_speed(FFPlayCore *core);

/* 设置音视频同步基准，取值为 FFPLAY_SYNC_xxx */
void ffplay_core_set_sync_mode(FFPlayCore *core, int mode);

/* 媒体总时长（微秒），未知时返回 -1 */
int64_t ffplay_core_get_duration(FFPlayCore *core);

/* 当前播放位置（微秒），取自主时钟；时钟尚未建立时返回 -1 */
int64_t ffplay_core_get_position(FFPlayCore *core);

int ffplay_core_has_video(const FFPlayCore *core);
int ffplay_core_has_audio(const FFPlayCore *core);

/* 是否为实时流（RTSP、RTP、UDP 等网络流） */
int ffplay_core_is_realtime(const FFPlayCore *core);

/*
 * 取画面。由界面线程按 FFPLAY_REFRESH_INTERVAL_MS 的周期调用。
 *
 * 返回值非 NULL 表示画面需要重绘，指向一帧 RGB32 图像。该帧归内核所有，
 * 只保证在下一次返回非 NULL 之前有效，调用方需要保留时请自行复制或增加引用计数。
 *
 * remaining_time 可以为 NULL；不为 NULL 时返回距离下一帧应当显示的剩余秒数。
 */
const AVFrame *ffplay_core_grab_video(FFPlayCore *core, double *remaining_time);

/*
 * 取声音。由音频输出线程在需要数据时调用，内核会用数据或静音填满 len 字节。
 * 数据格式与 audio_open 回调给出的参数一致。
 */
void ffplay_core_audio_pull(FFPlayCore *core, uint8_t *stream, int len);

/*
 * 建议的音频设备缓冲大小（字节数），对应 ffplay 打开音频设备时得到的缓冲大小。
 * 只有 audio_open 回调返回之后才有意义。
 */
int ffplay_core_get_audio_buffer_size(FFPlayCore *core);

#ifdef __cplusplus
}
#endif

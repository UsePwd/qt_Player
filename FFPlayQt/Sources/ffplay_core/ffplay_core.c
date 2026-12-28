/*
 * ffplay 内核，移植自 FFmpeg 9.1 的 fftools/ffplay.c（LGPL 2.1 或更高版本）。
 * 结构与函数名尽量保持和 ffplay 一致，方便对照上游代码。
 */

#include "ffplay_core.h"
#include "ffplay_port.h"

#include <math.h>
#include <limits.h>

#include "libavutil/avstring.h"
#include "libavutil/channel_layout.h"
#include "libavutil/dict.h"
#include "libavutil/fifo.h"
#include "libavutil/mathematics.h"
#include "libavutil/mem.h"
#include "libavutil/pixdesc.h"
#include "libavutil/samplefmt.h"
#include "libavutil/time.h"
#include "libavcodec/avcodec.h"
#include "libavformat/avformat.h"
#include "libswresample/swresample.h"
#include "libswscale/swscale.h"

#define MAX_QUEUE_SIZE (15 * 1024 * 1024)
#define MIN_FRAMES 25
#define EXTERNAL_CLOCK_MIN_FRAMES 2
#define EXTERNAL_CLOCK_MAX_FRAMES 10

/* 音频缓冲至少包含的采样数 */
#define AUDIO_MIN_BUFFER_SIZE 512
/* 音频回调频率的上限，用来换算合适的缓冲大小 */
#define AUDIO_MAX_CALLBACKS_PER_SEC 30

/* 音量最大值（与 ffplay 的 SDL_MIX_MAXVOLUME 相同） */
#define AUDIO_VOLUME_MAX 128

/* 低于最小阈值时不做音视频同步修正 */
#define AV_SYNC_THRESHOLD_MIN 0.04
/* 高于最大阈值时做音视频同步修正 */
#define AV_SYNC_THRESHOLD_MAX 0.1
/* 帧时长超过该值时不用重复帧来补偿同步 */
#define AV_SYNC_FRAMEDUP_THRESHOLD 0.1
/* 误差过大时不做修正 */
#define AV_NOSYNC_THRESHOLD 10.0

/* 修正同步时音频采样数允许的最大变化百分比 */
#define SAMPLE_CORRECTION_PERCENT_MAX 10

/* 直播流超过这么久读不到任何数据包，就认为已经断线 */
#define READ_STALL_TIMEOUT_US (5 * 1000000LL)

/* 实时流根据缓冲饱满程度调整外部时钟速度的范围 */
#define EXTERNAL_CLOCK_SPEED_MIN  0.900
#define EXTERNAL_CLOCK_SPEED_MAX  1.010
#define EXTERNAL_CLOCK_SPEED_STEP 0.001

/* 计算平均音视频差值时使用的样本数 */
#define AUDIO_DIFF_AVG_NB   20

typedef struct MyAVPacketList {
    AVPacket *pkt;
    int serial;
} MyAVPacketList;

/* 包队列：保存按序号（serial）标记的压缩数据包，跳转后序号会递增 */
typedef struct PacketQueue {
    AVFifo *pkt_list;
    int nb_packets;
    int size;
    int64_t duration;
    int abort_request;
    int serial;
    ff_mutex mutex;
    ff_cond cond;
} PacketQueue;

#define VIDEO_PICTURE_QUEUE_SIZE 3
#define SAMPLE_QUEUE_SIZE 9
#define FRAME_QUEUE_SIZE FFMAX(SAMPLE_QUEUE_SIZE, VIDEO_PICTURE_QUEUE_SIZE)

typedef struct AudioParams {
    int freq;
    AVChannelLayout ch_layout;
    enum AVSampleFormat fmt;
    int frame_size;
    int bytes_per_sec;
} AudioParams;

typedef struct Clock {
    double pts;           /* 时钟基准 */
    double pts_drift;     /* 时钟基准减去更新时钟时的时间 */
    double last_updated;
    double speed;
    int serial;           /* 时钟以该序号的包为基础 */
    int paused;
    int *queue_serial;    /* 指向当前包队列的序号，用来判断时钟是否过期 */
} Clock;

/* 帧队列里的一帧解码后的数据 */
typedef struct Frame {
    AVFrame *frame;
    int serial;
    double pts;           /* 显示时间戳 */
    double duration;      /* 估算的帧时长 */
    int width;
    int height;
    AVRational sar;
} Frame;

typedef struct FrameQueue {
    Frame queue[FRAME_QUEUE_SIZE];
    int rindex;
    int windex;
    int size;
    int max_size;
    int keep_last;
    int rindex_shown;
    ff_mutex mutex;
    ff_cond cond;
    PacketQueue *pktq;
} FrameQueue;

typedef struct Decoder {
    AVPacket *pkt;
    PacketQueue *queue;
    AVCodecContext *avctx;
    int pkt_serial;
    int finished;
    int packet_pending;
    ff_cond *empty_queue_cond;
    int64_t start_pts;
    AVRational start_pts_tb;
    int64_t next_pts;
    AVRational next_pts_tb;
    ff_thread *decoder_tid;
} Decoder;

/* 一个播放实例的全部状态，对应 ffplay 里原来的全局变量和 VideoState */
struct FFPlayCore {
    FFPlayCoreCallbacks callbacks;
    char *filename;
    AVDictionary *format_options;

    ff_thread *read_tid;
    int abort_request;
    int force_refresh;
    int paused;
    int last_paused;
    int queue_attachments_req;
    int seek_req;
    int seek_flags;
    int64_t seek_pos;
    int64_t seek_rel;
    int read_pause_return;
    AVFormatContext *ic;
    int realtime;
    int64_t duration;

    Clock audclk;
    Clock vidclk;
    Clock extclk;

    FrameQueue pictq;
    FrameQueue sampq;

    Decoder auddec;
    Decoder viddec;

    int audio_stream;
    int av_sync_type;

    double audio_clock;
    int audio_clock_serial;
    double audio_diff_cum; /* 用于计算音视频差值的平均值 */
    double audio_diff_avg_coef;
    double audio_diff_threshold;
    int audio_diff_avg_count;
    AVStream *audio_st;
    PacketQueue audioq;
    int audio_hw_buf_size;
    uint8_t *audio_buf;
    uint8_t *audio_buf1;
    unsigned int audio_buf_size; /* 字节数 */
    unsigned int audio_buf1_size;
    int audio_buf_index;         /* 字节数 */
    int audio_write_buf_size;
    int audio_volume;
    int muted;
    struct AudioParams audio_src;
    struct AudioParams audio_filter_src;
    struct AudioParams audio_tgt;
    struct SwrContext *swr_ctx;
    int64_t audio_callback_time;
    int frame_drops_early;
    int frame_drops_late;

    double frame_timer;
    int video_stream;
    AVStream *video_st;
    PacketQueue videoq;
    double max_frame_duration;  /* 单帧的最大时长，超过则视为时间戳不连续 */
    int eof;
    int eof_reported;
    struct SwsContext *sws_ctx;

    int seek_by_bytes;
    int infinite_buffer;
    int loop;
    int step;

    /* 播放倍速：录像/文件播放时为 1.0 以外的值，直播保持 1.0。界面线程写入，音频线程读取，用 speed_lock 保护 */
    ff_mutex speed_lock;
    double playback_speed;
    /* 倍速取样的位置：相对 audio_buf_index 所指的帧，再往后第几帧（小数） */
    double audio_speed_pos;
    double audio_speed_last;

    /*
     * 保护音频相关的数据（重采样器、输出参数、临时缓冲）：音频线程在 fill_audio 里使用它们，
     * 读线程在重连时会关闭或重新打开音频流、释放或重建它们，两边必须互斥。
     */
    ff_mutex audio_lock;

    /* 自动重连 */
    int reconnect_attempts;     /* 最多重连次数，0 表示不重连 */
    int reconnect_interval_ms;  /* 每次重连的间隔 */
    int64_t last_packet_time;   /* 最近一次读到数据包的时间，用来判断直播流是否断线 */
    char error_text[256];       /* 最近一次打开失败的原因 */

    ff_cond *continue_read_thread;
};


/* ---------------- 包队列 ---------------- */

static int packet_queue_put_private(PacketQueue *q, AVPacket *pkt)
{
    MyAVPacketList pkt1;
    int ret;

    if (q->abort_request)
        return -1;

    pkt1.pkt = pkt;
    pkt1.serial = q->serial;

    ret = av_fifo_write(q->pkt_list, &pkt1, 1);
    if (ret < 0)
        return ret;
    q->nb_packets++;
    q->size += pkt1.pkt->size + sizeof(pkt1);
    q->duration += pkt1.pkt->duration;
    ff_cond_signal(&q->cond);
    return 0;
}

static int packet_queue_put(PacketQueue *q, AVPacket *pkt)
{
    AVPacket *pkt1;
    int ret;

    pkt1 = av_packet_alloc();
    if (!pkt1) {
        av_packet_unref(pkt);
        return -1;
    }
    av_packet_move_ref(pkt1, pkt);

    ff_mutex_lock(&q->mutex);
    ret = packet_queue_put_private(q, pkt1);
    ff_mutex_unlock(&q->mutex);

    if (ret < 0)
        av_packet_free(&pkt1);

    return ret;
}

static int packet_queue_put_nullpacket(PacketQueue *q, AVPacket *pkt, int stream_index)
{
    pkt->stream_index = stream_index;
    return packet_queue_put(q, pkt);
}

static int packet_queue_init(PacketQueue *q)
{
    memset(q, 0, sizeof(PacketQueue));
    q->pkt_list = av_fifo_alloc2(1, sizeof(MyAVPacketList), AV_FIFO_FLAG_AUTO_GROW);
    if (!q->pkt_list)
        return AVERROR(ENOMEM);
    ff_mutex_init(&q->mutex);
    ff_cond_init(&q->cond);
    q->abort_request = 1;
    return 0;
}

static void packet_queue_flush(PacketQueue *q)
{
    MyAVPacketList pkt1;

    ff_mutex_lock(&q->mutex);
    while (av_fifo_read(q->pkt_list, &pkt1, 1) >= 0)
        av_packet_free(&pkt1.pkt);
    q->nb_packets = 0;
    q->size = 0;
    q->duration = 0;
    q->serial++;
    ff_mutex_unlock(&q->mutex);
}

static void packet_queue_destroy(PacketQueue *q)
{
    packet_queue_flush(q);
    av_fifo_freep2(&q->pkt_list);
}

static void packet_queue_abort(PacketQueue *q)
{
    ff_mutex_lock(&q->mutex);
    q->abort_request = 1;
    ff_cond_signal(&q->cond);
    ff_mutex_unlock(&q->mutex);
}

static void packet_queue_start(PacketQueue *q)
{
    ff_mutex_lock(&q->mutex);
    q->abort_request = 0;
    q->serial++;
    ff_mutex_unlock(&q->mutex);
}

/* 返回值：小于 0 表示已中止，0 表示没有数据包，大于 0 表示取到了数据包 */
static int packet_queue_get(PacketQueue *q, AVPacket *pkt, int block, int *serial)
{
    MyAVPacketList pkt1;
    int ret;

    ff_mutex_lock(&q->mutex);

    for (;;) {
        if (q->abort_request) {
            ret = -1;
            break;
        }

        if (av_fifo_read(q->pkt_list, &pkt1, 1) >= 0) {
            q->nb_packets--;
            q->size -= pkt1.pkt->size + sizeof(pkt1);
            q->duration -= pkt1.pkt->duration;
            av_packet_move_ref(pkt, pkt1.pkt);
            if (serial)
                *serial = pkt1.serial;
            av_packet_free(&pkt1.pkt);
            ret = 1;
            break;
        } else if (!block) {
            ret = 0;
            break;
        } else {
            ff_cond_wait(&q->cond, &q->mutex, -1);
        }
    }
    ff_mutex_unlock(&q->mutex);
    return ret;
}

/* ---------------- 解码器 ---------------- */

static int decoder_init(Decoder *d, AVCodecContext *avctx, PacketQueue *queue, ff_cond *empty_queue_cond)
{
    memset(d, 0, sizeof(Decoder));
    d->pkt = av_packet_alloc();
    if (!d->pkt)
        return AVERROR(ENOMEM);
    d->avctx = avctx;
    d->queue = queue;
    d->empty_queue_cond = empty_queue_cond;
    d->start_pts = AV_NOPTS_VALUE;
    d->pkt_serial = -1;
    packet_queue_start(d->queue);
    return 0;
}

static int decoder_decode_frame(Decoder *d, AVFrame *frame)
{
    int ret = AVERROR(EAGAIN);

    for (;;) {
        if (d->queue->serial == d->pkt_serial) {
            do {
                if (d->queue->abort_request)
                    return -1;

                if (d->avctx->codec_type == AVMEDIA_TYPE_VIDEO) {
                    ret = avcodec_receive_frame(d->avctx, frame);
                    if (ret >= 0)
                        frame->pts = frame->best_effort_timestamp;
                } else {
                    ret = avcodec_receive_frame(d->avctx, frame);
                    if (ret >= 0) {
                        AVRational tb = (AVRational){ 1, frame->sample_rate };
                        if (frame->pts != AV_NOPTS_VALUE)
                            frame->pts = av_rescale_q(frame->pts, d->avctx->pkt_timebase, tb);
                        else if (d->next_pts != AV_NOPTS_VALUE)
                            frame->pts = av_rescale_q(d->next_pts, d->next_pts_tb, tb);
                        if (frame->pts != AV_NOPTS_VALUE) {
                            d->next_pts = frame->pts + frame->nb_samples;
                            d->next_pts_tb = tb;
                        }
                    }
                }
                if (ret == AVERROR_EOF) {
                    d->finished = d->pkt_serial;
                    avcodec_flush_buffers(d->avctx);
                    return 0;
                }
                if (ret >= 0)
                    return 1;
            } while (ret != AVERROR(EAGAIN));
        }

        do {
            if (d->queue->nb_packets == 0)
                ff_cond_signal(d->empty_queue_cond);
            if (d->packet_pending) {
                d->packet_pending = 0;
            } else {
                int old_serial = d->pkt_serial;
                if (packet_queue_get(d->queue, d->pkt, 1, &d->pkt_serial) < 0)
                    return -1;
                if (old_serial != d->pkt_serial) {
                    avcodec_flush_buffers(d->avctx);
                    d->finished = 0;
                    d->next_pts = d->start_pts;
                    d->next_pts_tb = d->start_pts_tb;
                }
            }
            if (d->queue->serial == d->pkt_serial)
                break;
            av_packet_unref(d->pkt);
        } while (1);

        if (avcodec_send_packet(d->avctx, d->pkt) == AVERROR(EAGAIN)) {
            av_log(d->avctx, AV_LOG_ERROR, "Receive_frame and send_packet both returned EAGAIN, which is an API violation.\n");
            d->packet_pending = 1;
        } else {
            av_packet_unref(d->pkt);
        }
    }
}

static void decoder_destroy(Decoder *d)
{
    av_packet_free(&d->pkt);
    avcodec_free_context(&d->avctx);
}

/* ---------------- 帧队列 ---------------- */

static void frame_queue_unref_item(Frame *vp)
{
    av_frame_unref(vp->frame);
}

static int frame_queue_init(FrameQueue *f, PacketQueue *pktq, int max_size, int keep_last)
{
    int i;
    memset(f, 0, sizeof(FrameQueue));
    ff_mutex_init(&f->mutex);
    ff_cond_init(&f->cond);
    f->pktq = pktq;
    f->max_size = FFMIN(max_size, FRAME_QUEUE_SIZE);
    f->keep_last = !!keep_last;
    for (i = 0; i < f->max_size; i++)
        if (!(f->queue[i].frame = av_frame_alloc()))
            return AVERROR(ENOMEM);
    return 0;
}

static void frame_queue_destroy(FrameQueue *f)
{
    int i;
    for (i = 0; i < f->max_size; i++) {
        Frame *vp = &f->queue[i];
        frame_queue_unref_item(vp);
        av_frame_free(&vp->frame);
    }
}

static void frame_queue_signal(FrameQueue *f)
{
    ff_mutex_lock(&f->mutex);
    ff_cond_signal(&f->cond);
    ff_mutex_unlock(&f->mutex);
}

static Frame *frame_queue_peek(FrameQueue *f)
{
    return &f->queue[(f->rindex + f->rindex_shown) % f->max_size];
}

static Frame *frame_queue_peek_next(FrameQueue *f)
{
    return &f->queue[(f->rindex + f->rindex_shown + 1) % f->max_size];
}

/* 当前正在显示的那一帧 */
static Frame *frame_queue_peek_last(FrameQueue *f)
{
    return &f->queue[f->rindex];
}

/* 等到队列里有空位，返回可写入的位置 */
static Frame *frame_queue_peek_writable(FrameQueue *f)
{
    ff_mutex_lock(&f->mutex);
    while (f->size >= f->max_size && !f->pktq->abort_request)
        ff_cond_wait(&f->cond, &f->mutex, -1);
    ff_mutex_unlock(&f->mutex);

    if (f->pktq->abort_request)
        return NULL;

    return &f->queue[f->windex];
}

/* 等到队列里有可读的帧，返回可读取的位置 */
static Frame *frame_queue_peek_readable(FrameQueue *f)
{
    ff_mutex_lock(&f->mutex);
    while (f->size - f->rindex_shown <= 0 && !f->pktq->abort_request)
        ff_cond_wait(&f->cond, &f->mutex, -1);
    ff_mutex_unlock(&f->mutex);

    if (f->pktq->abort_request)
        return NULL;

    return &f->queue[(f->rindex + f->rindex_shown) % f->max_size];
}

static void frame_queue_push(FrameQueue *f)
{
    if (++f->windex == f->max_size)
        f->windex = 0;
    ff_mutex_lock(&f->mutex);
    f->size++;
    ff_cond_signal(&f->cond);
    ff_mutex_unlock(&f->mutex);
}

/* 当前帧显示完毕，前进到下一帧 */
static void frame_queue_next(FrameQueue *f)
{
    if (f->keep_last && !f->rindex_shown) {
        f->rindex_shown = 1;
        return;
    }
    frame_queue_unref_item(&f->queue[f->rindex]);
    if (++f->rindex == f->max_size)
        f->rindex = 0;
    ff_mutex_lock(&f->mutex);
    f->size--;
    ff_cond_signal(&f->cond);
    ff_mutex_unlock(&f->mutex);
}

/* 队列里尚未显示的帧数 */
static int frame_queue_nb_remaining(FrameQueue *f)
{
    return f->size - f->rindex_shown;
}

static void decoder_abort(Decoder *d, FrameQueue *fq)
{
    packet_queue_abort(d->queue);
    frame_queue_signal(fq);
}

/* ---------------- 时钟 ---------------- */

/*
 * 【音视频同步的基础：时钟】
 *
 * 播放器里有三个“时钟”，每个时钟回答同一个问题：“现在应该播放到第几秒了？”
 *   audclk（音频时钟）：根据声音数据的时间戳推算出来的播放时刻
 *   vidclk（视频时钟）：根据画面数据的时间戳推算出来的播放时刻
 *   extclk（外部时钟）：不依赖任何一路数据，只按本地时间往前走，作用是备用的“标准时间”
 *
 * 时间戳（pts，Presentation Timestamp）的含义：每一个声音帧、每一幅画面都带有一个数字，
 * 表示“它应该在第几秒播放/显示”。例如某一帧画面的 pts 是 5.5，意思是它应该在视频的第 5.5 秒显示。
 * 时间戳的单位随流的不同而不同，代码里会统一换算成“秒”。
 *
 * 一个时钟只记录三样东西：
 *   pts          最近一次对表时的时间戳（秒），即“那一瞬间播放到哪里”
 *   last_updated 最近一次对表的本地时刻（秒）
 *   pts_drift    pts - last_updated，即“时间戳比本地时刻领先多少”
 * 以后任何时刻想知道“现在播放到哪里”，只要用“本地时刻 + 领先量”就能算出来，不需要再看数据。
 * 这就是 get_clock() 做的事情。
 *
 * 有了时钟，音画是否同步的判断就变得很简单：
 *   视频时钟的值 - 音频时钟的值 > 0  ：画面超前于声音
 *   视频时钟的值 - 音频时钟的值 < 0  ：画面落后于声音
 * 整个同步的目标，就是让这个差值保持在很小的范围内。
 *
 * 时钟里另外三个成员：
 *   speed   走时速度。1.0 表示正常速度；倍速播放时声音和画面用同一个速度走时
 *   paused  是否暂停。暂停时时钟停在 pts 不再往前走
 *   serial  这一时刻钟对应的是“第几批数据”。跳转或者重连之后，旧数据全部作废，
 *           serial 会变化；时钟的 serial 和数据队列的 serial 不一致时，时钟视为无效（返回 NAN）
 */

static double get_clock(Clock *c)
{
    /* 时钟对应的数据批次已经作废（跳转、重连之后），这个时钟暂时不可用 */
    if (*c->queue_serial != c->serial)
        return NAN;
    if (c->paused) {
        /* 暂停：时钟停在对表时的位置 */
        return c->pts;
    } else {
        double time = av_gettime_relative() / 1000000.0;
        /*
         * 正常走时。把公式展开更容易理解：
         *   返回值 = pts_drift + (time - last_updated) * speed
         *          = pts + (本地经过的时间) * 走时速度
         * 也就是“对表时的播放位置，加上这段时间按速度折算后应该前进的量”。
         * 倍速为 2 时，本地过了 1 秒，播放位置前进 2 秒。
         */
        return c->pts_drift + time - (time - c->last_updated) * (1.0 - c->speed);
    }
}

/* 对表：记录“在本地时刻 time 这一刻，播放位置是 pts” */
static void set_clock_at(Clock *c, double pts, int serial, double time)
{
    c->pts = pts;
    c->last_updated = time;
    c->pts_drift = c->pts - time;
    c->serial = serial;
}

static void set_clock(Clock *c, double pts, int serial)
{
    double time = av_gettime_relative() / 1000000.0;
    set_clock_at(c, pts, serial, time);
}

/*
 * 修改时钟的走时速度。
 * 必须先按当前速度读出此刻的播放位置、重新对一次表，再改速度；
 * 否则“领先量”还是按旧速度算出来的，改速度的那一瞬间播放位置会突然跳动。
 */
static void set_clock_speed(Clock *c, double speed)
{
    set_clock(c, get_clock(c), c->serial);
    c->speed = speed;
}

static void init_clock(Clock *c, int *queue_serial)
{
    c->speed = 1.0;
    c->paused = 0;
    c->queue_serial = queue_serial;
    set_clock(c, NAN, -1);
}

/*
 * 让一个时钟“跟随”另一个时钟：两者的播放位置相差太大时，直接把前者对表到后者。
 * 本工程里只用于让外部时钟（extclk）跟随音频时钟或视频时钟，保证三个时钟大致一致。
 * c 是被调整的时钟，slave 是它要跟随的时钟。
 */
static void sync_clock_to_slave(Clock *c, Clock *slave)
{
    double clock = get_clock(c);
    double slave_clock = get_clock(slave);
    /* slave_clock 有效，并且（c 无效 或者 两者相差超过 10 秒）时才对表 */
    if (!isnan(slave_clock) && (isnan(clock) || fabs(clock - slave_clock) > AV_NOSYNC_THRESHOLD))
        set_clock(c, slave_clock, slave->serial);
}

/*
 * 选出“主时钟”：同步时以谁为准。
 *
 * 同步的原则是“以一路为准，让另一路去追它”，以谁为准就称谁为主时钟。规则如下：
 *   配置为“以音频为准”（本工程的默认做法）：
 *       有音频流  -> 以音频为准
 *       没有音频流 -> 以外部时钟为准（没有声音可以让画面对齐，只能对齐本地时间）
 *   配置为“以视频为准”：有视频流就以视频为准，否则以音频为准
 *   配置为“以外部时钟为准”：一律以外部时钟为准
 *
 * 为什么默认以音频为准：人对“声音断断续续”比“画面跳一下”敏感得多。
 * 声音一旦变慢或丢掉一段，人马上能听出来；而画面多显示一次或者少显示一帧，很难察觉。
 * 所以让声音按自己的节奏连续播放，画面去配合声音。
 */
static int get_master_sync_type(FFPlayCore *is)
{
    if (is->av_sync_type == FFPLAY_SYNC_VIDEO_MASTER) {
        if (is->video_st)
            return FFPLAY_SYNC_VIDEO_MASTER;
        else
            return FFPLAY_SYNC_AUDIO_MASTER;
    } else if (is->av_sync_type == FFPLAY_SYNC_AUDIO_MASTER) {
        if (is->audio_st)
            return FFPLAY_SYNC_AUDIO_MASTER;
        else
            return FFPLAY_SYNC_EXTERNAL_CLOCK;
    } else {
        return FFPLAY_SYNC_EXTERNAL_CLOCK;
    }
}

/* 主时钟当前的值 */
static double get_master_clock(FFPlayCore *is)
{
    double val;

    switch (get_master_sync_type(is)) {
        case FFPLAY_SYNC_VIDEO_MASTER:
            val = get_clock(&is->vidclk);
            break;
        case FFPLAY_SYNC_AUDIO_MASTER:
            val = get_clock(&is->audclk);
            break;
        default:
            val = get_clock(&is->extclk);
            break;
    }
    return val;
}

/*
 * 调整外部时钟的走时速度（只在“以外部时钟为准”且是直播流时使用）。
 * 外部时钟不看数据，所以用“队列里积压了多少数据”来判断网络供数据的速度是快还是慢：
 *   音频或视频的待处理数据太少（少于 2 个包）-> 数据供不上，让时钟走得慢一点（每次减 0.001，最低 0.9 倍）
 *   音频和视频的待处理数据都很多（多于 10 个包）-> 数据有富余，让时钟走得快一点（每次加 0.001，最高 1.01 倍）
 *   介于两者之间 -> 逐渐回到 1.0 倍
 */
static void check_external_clock_speed(FFPlayCore *is)
{
    if (is->video_stream >= 0 && is->videoq.nb_packets <= EXTERNAL_CLOCK_MIN_FRAMES ||
        is->audio_stream >= 0 && is->audioq.nb_packets <= EXTERNAL_CLOCK_MIN_FRAMES) {
        set_clock_speed(&is->extclk, FFMAX(EXTERNAL_CLOCK_SPEED_MIN, is->extclk.speed - EXTERNAL_CLOCK_SPEED_STEP));
   } else if ((is->video_stream < 0 || is->videoq.nb_packets > EXTERNAL_CLOCK_MAX_FRAMES) &&
              (is->audio_stream < 0 || is->audioq.nb_packets > EXTERNAL_CLOCK_MAX_FRAMES)) {
        set_clock_speed(&is->extclk, FFMIN(EXTERNAL_CLOCK_SPEED_MAX, is->extclk.speed + EXTERNAL_CLOCK_SPEED_STEP));
   } else {
       double speed = is->extclk.speed;
       if (speed != 1.0)
           set_clock_speed(&is->extclk, speed + EXTERNAL_CLOCK_SPEED_STEP * (1.0 - speed) / fabs(1.0 - speed));
   }
}


/* ---------------- 控制 ---------------- */

/* 跳转，由界面线程调用 */
static void stream_seek(FFPlayCore *is, int64_t pos, int64_t rel, int by_bytes)
{
    if (!is->seek_req) {
        is->seek_pos = pos;
        is->seek_rel = rel;
        is->seek_flags &= ~AVSEEK_FLAG_BYTE;
        if (by_bytes)
            is->seek_flags |= AVSEEK_FLAG_BYTE;
        is->seek_req = 1;
        ff_cond_signal(is->continue_read_thread);
    }
}

/*
 * 暂停或继续。
 * 暂停时时钟停止走时（时钟里 paused 为真时 get_clock 固定返回 pts），恢复时又从暂停的位置继续，
 * 所以音画两路的播放位置在暂停期间都不会变化，恢复后仍然保持同步。
 * frame_timer 记录的是“本地时刻”，暂停期间本地时间照常流逝，所以恢复时要把暂停经过的时间补上，
 * 否则恢复后画面会被判定为“迟到了很久”。
 */
static void stream_toggle_pause(FFPlayCore *is)
{
    if (is->paused) {
        is->frame_timer += av_gettime_relative() / 1000000.0 - is->vidclk.last_updated;
        if (is->read_pause_return != AVERROR(ENOSYS)) {
            is->vidclk.paused = 0;
        }
        set_clock(&is->vidclk, get_clock(&is->vidclk), is->vidclk.serial);
    }
    set_clock(&is->extclk, get_clock(&is->extclk), is->extclk.serial);
    is->paused = is->audclk.paused = is->vidclk.paused = is->extclk.paused = !is->paused;
}

static void toggle_pause(FFPlayCore *is)
{
    stream_toggle_pause(is);
    is->step = 0;
}

static void step_to_next_frame(FFPlayCore *is)
{
    /* 暂停状态下先恢复播放，然后单步 */
    if (is->paused)
        stream_toggle_pause(is);
    is->step = 1;
}

/* ---------------- 视频刷新 ---------------- */

/*
 * 【视频如何配合主时钟】计算当前这幅画面应该在屏幕上停留多长时间。
 * delay 是按时间戳算出来的“本来应该停留的时间”，函数返回“考虑同步之后实际停留的时间”。
 *
 * 做法：比较视频时钟和主时钟，得到差值 diff（视频播放位置 - 主时钟播放位置）。
 *   diff < 0：画面落后（这帧本来该更早显示），缩短停留时间，让后面的画面赶快跟上。
 *   diff > 0：画面超前（这帧显示得太早了），延长停留时间，让后面的画面等一等。
 *
 * sync_threshold（同步门限）：差值小于它就不处理。取“本帧时长”和 40~100 毫秒范围的中值，
 * 即 clamp(本帧时长, 0.04, 0.1)。设置门限是为了避免每一帧都微调，那样画面会忽快忽慢地抖动。
 *
 * 三条处理规则：
 *   1. diff <= -门限（落后）：停留时间直接加上 diff。例如本来停 40 毫秒，落后了 30 毫秒，就只停 10 毫秒；
 *      落后得比停留时间还多时，停留时间变成 0，紧接着显示下一帧。
 *   2. diff >= 门限，并且本帧时长超过 0.1 秒（超前）：停留时间加上 diff。这种长帧（比如一帧就是一秒）
 *      不能用“重复显示一次”的办法，因为重复一次就多出一整秒，所以改用延长停留时间。
 *   3. diff >= 门限（超前，普通帧）：停留时间加倍，相当于把当前这一帧多显示一次。
 *
 * fabs(diff) < max_frame_duration 这个条件：差值大到超过一帧的最大时长，多半是时间戳出错或者刚跳转过，
 * 这种情况下不做调节，否则会长时间卡在同一帧上。
 */
static double compute_target_delay(double delay, FFPlayCore *is)
{
    double sync_threshold, diff = 0;

    /* 以视频为主时钟时，画面就是标准，不需要调整 */
    if (get_master_sync_type(is) != FFPLAY_SYNC_VIDEO_MASTER) {
        /* 视频不是主时钟时，通过丢帧或重复帧来纠正较大的偏差 */
        diff = get_clock(&is->vidclk) - get_master_clock(is);

        sync_threshold = FFMAX(AV_SYNC_THRESHOLD_MIN, FFMIN(AV_SYNC_THRESHOLD_MAX, delay));
        if (!isnan(diff) && fabs(diff) < is->max_frame_duration) {
            if (diff <= -sync_threshold)
                delay = FFMAX(0, delay + diff);          /* 规则 1：落后，缩短停留时间 */
            else if (diff >= sync_threshold && delay > AV_SYNC_FRAMEDUP_THRESHOLD)
                delay = delay + diff;                    /* 规则 2：超前且是长帧，延长停留时间 */
            else if (diff >= sync_threshold)
                delay = 2 * delay;                       /* 规则 3：超前，多显示一次这一帧 */
        }
    }

    return delay;
}

/*
 * 计算画面 vp 的显示时长：用“下一帧的时间戳 - 当前帧的时间戳”。
 * 如果相邻两帧时间戳的差不合理（不是正数、超过一帧的最大时长），就改用按帧率估算的时长。
 * 倍速播放时每一帧在屏幕上停留的时间相应缩短。
 */
static double vp_duration(FFPlayCore *is, Frame *vp, Frame *nextvp)
{
    if (vp->serial == nextvp->serial) {
        double duration = nextvp->pts - vp->pts;
        if (isnan(duration) || duration <= 0 || duration > is->max_frame_duration)
            duration = vp->duration;
        /* 倍速播放时每一帧在屏幕上停留的时间相应缩短 */
        return duration / is->playback_speed;
    } else {
        return 0.0;
    }
}

/*
 * 一幅画面被显示出去之后调用：把视频时钟对表到这幅画面的时间戳。
 * 于是“视频时钟的值”总是表示“此刻屏幕上显示的是第几秒的画面”。
 * 同时让外部时钟跟随视频时钟。
 */
static void update_video_pts(FFPlayCore *is, double pts, int serial)
{
    /* 更新当前视频时间戳 */
    set_clock(&is->vidclk, pts, serial);
    sync_clock_to_slave(&is->extclk, &is->vidclk);
}

/*
 * 【视频同步的核心】视频刷新，对应 ffplay 的 video_refresh()。由界面线程周期性调用（本工程约每 10 毫秒一次）。
 * 返回需要重绘的帧，不需要重绘时返回 NULL。
 *
 * 画面队列 pictq 里存放着“已经解码好、等着显示”的画面。本函数每次被调用时做一件事：
 * 判断“队列里下一幅画面此刻是否该显示了”。该显示就把它取出来交给界面；不该显示就什么也不做，
 * 并通过 remaining_time 告诉调用方“距离下一幅画面显示还有多久”。
 *
 * 核心思路：像排队一样，每一幅画面都有它的“计划显示时刻”，按顺序一幅接一幅地显示。
 *   frame_timer 记录的是“上一幅画面是在什么时刻显示的”。
 *   frame_timer + delay 就是“下一幅画面的计划显示时刻”，其中 delay 由 compute_target_delay() 算出，
 *   它已经把音画偏差的修正包含在内：画面落后时 delay 变短，画面超前时 delay 变长。
 * 所以只要严格按这个计划显示，画面就会自然地跟随主时钟（声音）。
 *
 * 每次调用依次经过下面几步：
 *   1. 队列空 -> 什么都不做（没有画面可显示，比如网络卡顿、刚开始播放）。
 *   2. 队列里的画面如果是跳转、重连之前的旧数据，直接丢弃，重新从第 1 步开始。
 *   3. 上一幅画面和这一幅不属于同一批数据（刚跳转过），把 frame_timer 重设为当前时刻，从现在重新排计划。
 *   4. 暂停状态 -> 不取出新画面，只是继续显示当前这一幅。
 *   5. 计算 delay，比较“当前时刻”和“计划显示时刻”：
 *        还没到 -> 把还要等多久告诉调用方，继续显示当前这一幅。
 *        到了   -> 进入第 6 步。
 *   6. 把计划显示时刻往后推一个 delay；更新视频时钟（对表到这一幅画面的时间戳）。
 *   7. 如果已经明显落后（连下一幅画面的显示时刻也过了），跳过这一幅不显示，回到第 2 步。
 *   8. 取出这一幅画面，设置 force_refresh，函数返回它，界面把它画出来。
 */
static const AVFrame *video_refresh(FFPlayCore *is, double *remaining_time)
{
    double time;

    if (!is->paused && get_master_sync_type(is) == FFPLAY_SYNC_EXTERNAL_CLOCK && is->realtime)
        check_external_clock_speed(is);

    if (is->video_st) {
retry:
        if (frame_queue_nb_remaining(&is->pictq) == 0) {
            // 队列里没有可显示的画面
        } else {
            double last_duration, duration, delay;
            Frame *vp, *lastvp;

            /* 取出画面 */
            lastvp = frame_queue_peek_last(&is->pictq);
            vp = frame_queue_peek(&is->pictq);

            if (vp->serial != is->videoq.serial) {
                /* 旧数据的画面不显示：取出并丢掉，重新从队列头开始判断 */
                frame_queue_next(&is->pictq);
                goto retry;
            }

            /* 新一批数据的第一幅画面：从“现在”开始安排显示计划 */
            if (lastvp->serial != vp->serial)
                is->frame_timer = av_gettime_relative() / 1000000.0;

            if (is->paused)
                goto display;

            /*
             * last_duration：上一幅画面按时间戳算出来的显示时长（下一幅的 pts - 上一幅的 pts）。
             * delay：考虑音画同步修正之后的实际显示时长（见 compute_target_delay）。
             */
            last_duration = vp_duration(is, lastvp, vp);
            delay = compute_target_delay(last_duration, is);

            time = av_gettime_relative() / 1000000.0;
            /* 当前时刻早于“计划显示时刻”：还没轮到下一幅画面，把还要等多久告诉调用方 */
            if (time < is->frame_timer + delay) {
                *remaining_time = FFMIN(is->frame_timer + delay - time, *remaining_time);
                goto display;
            }

            /* 计划显示时刻往后推一个 delay，作为再下一幅画面的基准 */
            is->frame_timer += delay;
            /* 落后得太多（超过 0.1 秒）：不再追赶，把计划显示时刻重设为当前时刻，从这里重新开始排。
             * 否则 frame_timer 会一直停在过去的某个时刻，后面每一幅画面都会被判定为“迟到” */
            if (delay > 0 && time - is->frame_timer > AV_SYNC_THRESHOLD_MAX)
                is->frame_timer = time;

            /* 把视频时钟对表到这一幅画面的时间戳：从这一刻起，视频时钟表示“屏幕上显示的是这一秒的画面” */
            ff_mutex_lock(&is->pictq.mutex);
            if (!isnan(vp->pts))
                update_video_pts(is, vp->pts, vp->serial);
            ff_mutex_unlock(&is->pictq.mutex);

            /*
             * 迟到丢帧（late drop）：这一幅画面的时间戳已经更新到视频时钟里，
             * 上面的 compute_target_delay 会发现画面落后，但那要等到处理“下一幅”时才生效。
             * 如果这一幅已经迟到很多（连下一幅画面的显示时刻都已经过了），它就没有显示的必要了：
             * 显示它只会让画面比声音更落后。所以跳过它，直接去取下一幅。
             * 条件：队列里还有后续画面、不是单步播放、视频不是主时钟。
             */
            if (frame_queue_nb_remaining(&is->pictq) > 1) {
                Frame *nextvp = frame_queue_peek_next(&is->pictq);
                duration = vp_duration(is, vp, nextvp);
                if (!is->step && get_master_sync_type(is) != FFPLAY_SYNC_VIDEO_MASTER && time > is->frame_timer + duration) {
                    is->frame_drops_late++;      /* 统计：解码之后才丢弃的画面数 */
                    frame_queue_next(&is->pictq);
                    goto retry;
                }
            }

            /* 取出这一幅画面，标记“需要重绘”，函数末尾把它返回给界面 */
            frame_queue_next(&is->pictq);
            is->force_refresh = 1;

            if (is->step && !is->paused)
                stream_toggle_pause(is);
        }
display:
        if (is->force_refresh && is->pictq.rindex_shown) {
            is->force_refresh = 0;
            return frame_queue_peek_last(&is->pictq)->frame;
        }
    }
    is->force_refresh = 0;
    return NULL;
}

/* ---------------- 视频解码线程 ---------------- */

static int queue_picture(FFPlayCore *is, AVFrame *src_frame, double pts, double duration, int serial)
{
    Frame *vp;

    if (!(vp = frame_queue_peek_writable(&is->pictq)))
        return -1;

    vp->sar = src_frame->sample_aspect_ratio;
    vp->width = src_frame->width;
    vp->height = src_frame->height;
    vp->pts = pts;
    vp->duration = duration;
    vp->serial = serial;

    av_frame_move_ref(vp->frame, src_frame);
    frame_queue_push(&is->pictq);
    return 0;
}

/*
 * 【提前丢帧】解码一帧视频；返回 1 表示得到画面，0 表示这一帧被丢弃，小于 0 表示出错。
 *
 * 画面解码之后要放进画面队列排队等待显示。如果解码出来时就已经比声音落后，
 * 那么它即使排上队，显示的时候也只会让画面更落后，白白占用解码和显示的时间。
 * 所以在这里先判断一次：已经落后的画面不进队列，直接丢掉。
 *
 * 判断方法：用这一帧的时间戳和主时钟比较。
 *   diff = 本帧的时间戳 - 主时钟的值
 *   diff < 0 表示这一帧本来应该在过去某个时刻显示，也就是已经落后了。
 * 这一步丢掉的画面计入 frame_drops_early；在 video_refresh 里显示时丢掉的画面计入 frame_drops_late。
 *
 * 为什么只丢“落后”的，不处理“超前”的：超前的画面只要在队列里排队等一等就好，
 * 由 video_refresh 按计划时刻显示它即可。
 */
static int get_video_frame(FFPlayCore *is, AVFrame *frame)
{
    int got_picture;

    if ((got_picture = decoder_decode_frame(&is->viddec, frame)) < 0)
        return -1;

    if (got_picture) {
        double dpts = NAN;

        if (frame->pts != AV_NOPTS_VALUE)
            dpts = av_q2d(is->video_st->time_base) * frame->pts;

        frame->sample_aspect_ratio = av_guess_sample_aspect_ratio(is->ic, is->video_st, frame);

        /*
         * 提前丢帧的四个条件（全部满足才丢）：
         *   1. 差值在 10 秒以内：差值太大说明时间戳不可信或者是刚跳转，不能据此丢帧；
         *   2. 本帧时间戳早于主时钟（diff < 0），即已经落后；
         *   3. 视频时钟对应的就是这批数据（时钟的值可以用来比较）；
         *   4. 队列里还有没解码的视频数据：如果这是最后一帧，保留它，否则画面会停在上一帧。
         */
        if (get_master_sync_type(is) != FFPLAY_SYNC_VIDEO_MASTER) {
            if (frame->pts != AV_NOPTS_VALUE) {
                double diff = dpts - get_master_clock(is);
                if (!isnan(diff) && fabs(diff) < AV_NOSYNC_THRESHOLD &&
                    diff < 0 &&
                    is->viddec.pkt_serial == is->vidclk.serial &&
                    is->videoq.nb_packets) {
                    is->frame_drops_early++;
                    av_frame_unref(frame);
                    got_picture = 0;
                }
            }
        }
    }

    return got_picture;
}

/* 把解码得到的图像转成界面可以直接使用的 RGB32，替代 ffplay 里的纹理上传 */
static int convert_to_rgb(FFPlayCore *is, const AVFrame *src, AVFrame *dst)
{
    struct SwsContext *const previous = is->sws_ctx;

    is->sws_ctx = sws_getCachedContext(is->sws_ctx,
                                       src->width, src->height, src->format,
                                       src->width, src->height, AV_PIX_FMT_RGB32,
                                       SWS_BILINEAR, NULL, NULL, NULL);
    if (!is->sws_ctx)
        return AVERROR(ENOMEM);

    av_frame_unref(dst);
    /* 新建转换器时明确告诉它输入的色阶范围。不设置的话，全色阶的输入（yuvj 开头的格式，摄像头常见）
     * 每转换一帧都会打印一条“deprecated pixel format used”的警告 */
    if (is->sws_ctx != previous)
    {
        const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(src->format);
        const int full_range = src->color_range == AVCOL_RANGE_JPEG ||
                               (desc && strncmp(desc->name, "yuvj", 4) == 0);

        /* 输出是 RGB，本身就是全色阶，所以第五个参数固定为 1 */
        sws_setColorspaceDetails(is->sws_ctx, sws_getCoefficients(SWS_CS_DEFAULT), full_range,
                                 sws_getCoefficients(SWS_CS_DEFAULT), 1, 0, 1 << 16, 1 << 16);
    }

    dst->format = AV_PIX_FMT_RGB32;
    dst->width = src->width;
    dst->height = src->height;
    if (av_frame_get_buffer(dst, 0) < 0)
        return AVERROR(ENOMEM);

    sws_scale(is->sws_ctx, (const uint8_t * const *)src->data, src->linesize,
              0, src->height, dst->data, dst->linesize);
    dst->sample_aspect_ratio = src->sample_aspect_ratio;
    return 0;
}

static int video_thread(void *arg)
{
    FFPlayCore *is = arg;
    AVFrame *frame = av_frame_alloc();
    AVFrame *rgb = av_frame_alloc();
    double pts;
    double duration;
    int ret;
    AVRational tb = is->video_st->time_base;
    AVRational frame_rate = av_guess_frame_rate(is->ic, is->video_st, NULL);

    if (!frame || !rgb)
        goto the_end;

    for (;;) {
        ret = get_video_frame(is, frame);
        if (ret < 0)
            goto the_end;
        if (!ret)
            continue;

        /* 换算成“秒”：帧的 pts 乘以视频流的时间基（每个单位代表多少秒） */
        pts = (frame->pts == AV_NOPTS_VALUE) ? NAN : frame->pts * av_q2d(tb);
        /* 按帧率算出每帧时长（秒），相邻帧时间戳的差不合理时用它来估算 */
        duration = (frame_rate.num && frame_rate.den) ? av_q2d((AVRational){ frame_rate.den, frame_rate.num }) : 0;
        if ((ret = convert_to_rgb(is, frame, rgb)) < 0)
            goto the_end;
        ret = queue_picture(is, rgb, pts, duration, is->viddec.pkt_serial);
        av_frame_unref(frame);
        if (ret < 0)
            goto the_end;
    }

the_end:
    av_frame_free(&rgb);
    av_frame_free(&frame);
    return 0;
}


/* ---------------- 音频 ---------------- */

/*
 * 【音频如何配合主时钟】返回为了更好的同步所需要的采样数。
 *
 * 只有在“音频不是主时钟”时才需要调整（例如没有音频流、或者配置为以视频/外部时钟为准时）。
 * 如果以音频为准，这里不做任何调整，原样返回。
 *
 * 思路：声音设备播放声音的速度是固定的，不能让声音“等一等”或者“跳过一段”，
 * 否则人耳能听出断续。所以音频的调整方式非常温和：在每一块声音里多放或者少放几个采样。
 *   音频时钟超前于主时钟 -> 这一块多放一点数据（多出的部分通过重采样在时间上略微拉长，播放时间变长，进度就慢下来）
 *   音频时钟落后于主时钟 -> 这一块少放一点数据（播放时间变短，进度就赶上去）
 * 每次的调整幅度限制在 ±10% 以内，人耳听不出速度的微小变化。
 *
 * 为什么用“平均值”：单次的差值有噪声，所以用指数平均把多次测量结果平滑后再判断，
 * 只有平均偏差超过 audio_diff_threshold 时才调整，避免频繁地忽快忽慢。
 */
static int synchronize_audio(FFPlayCore *is, int nb_samples)
{
    int wanted_nb_samples = nb_samples;

    if (get_master_sync_type(is) != FFPLAY_SYNC_AUDIO_MASTER) {
        double diff, avg_diff;
        int min_nb_samples, max_nb_samples;

        /* 音频时钟的值 - 主时钟的值：大于 0 表示声音超前，小于 0 表示声音落后 */
        diff = get_clock(&is->audclk) - get_master_clock(is);

        if (!isnan(diff) && fabs(diff) < AV_NOSYNC_THRESHOLD) {
            /* 指数平均：历史值乘以一个小于 1 的系数，再加上这次的差值 */
            is->audio_diff_cum = diff + is->audio_diff_avg_coef * is->audio_diff_cum;
            if (is->audio_diff_avg_count < AUDIO_DIFF_AVG_NB) {
                /* 测量次数还不够，无法得到可靠的估计 */
                is->audio_diff_avg_count++;
            } else {
                /* 估计音视频差值 */
                avg_diff = is->audio_diff_cum * (1.0 - is->audio_diff_avg_coef);

                /* 平均偏差超过门限才调整 */
                if (fabs(avg_diff) >= is->audio_diff_threshold) {
                    /* 按“偏差多少秒，就补多少秒的采样”算出想要的采样数 */
                    wanted_nb_samples = nb_samples + (int)(diff * is->audio_src.freq);
                    /* 调整幅度限制在 ±10% 以内 */
                    min_nb_samples = ((nb_samples * (100 - SAMPLE_CORRECTION_PERCENT_MAX) / 100));
                    max_nb_samples = ((nb_samples * (100 + SAMPLE_CORRECTION_PERCENT_MAX) / 100));
                    wanted_nb_samples = av_clip(wanted_nb_samples, min_nb_samples, max_nb_samples);
                }
            }
        } else {
            /* 差值太大：可能是开头的时间戳错误，重置平均值 */
            is->audio_diff_avg_count = 0;
            is->audio_diff_cum       = 0;
        }
    }

    return wanted_nb_samples;
}

/*
 * 解码一帧音频并返回其未压缩数据的大小（字节数）。
 * 解码、重采样后的数据存放在 is->audio_buf 中。
 *
 * 【重要】这个函数可能会“等待”，所以只能由音频线程调用，绝不能在界面线程里调用。
 *
 * 背景：解码好的音频帧由音频解码线程放进 sampq 队列，本函数从队列里取。
 * 网络断开、直播卡顿、或者解码速度跟不上时，队列里可能暂时没有帧。此时有两种做法：
 *   a. 立即返回，输出一小段静音 —— 实现简单，但网络稍有抖动声音就会断续；
 *   b. 在这里稍等片刻（上限是半个音频缓冲的播放时间），等解码线程把帧送过来 —— 声音更连续。
 * ffplay 采用的是做法 b。原版 ffplay 里本函数由 SDL 的音频回调线程调用，在那个线程里等待没有问题。
 *
 * 本工程曾经出现的严重问题（断网后整个界面“未响应”）就出在这里：
 * Qt 的 Windows 音频插件是在“界面线程”里向播放器要声音数据的。当时界面线程直接调用到这个函数，
 * 断网后 9 路播放器轮流在界面线程里执行下面这个“等待循环”，界面线程的时间全部花在睡眠上，
 * 没有空闲处理鼠标点击和窗口重绘，Windows 就把程序标记为“未响应”。
 * 现在每一路播放器都有一个独立的音频线程（见 VideoPlayer.cpp 的 audioPullLoop），
 * 等待发生在那个线程里，界面线程只从一个缓冲区里取现成的数据，不会等待。
 */
static int audio_decode_frame(FFPlayCore *is)
{
    int data_size, resampled_data_size;
    int wanted_nb_samples;
    Frame *af;

    /* 暂停时不输出声音。调用方会按“没有数据”处理，输出静音 */
    if (is->paused)
        return -1;

    do {
        /*
         * 等待音频帧队列里出现可用的帧。
         *
         * 两个退出条件，满足任意一个就不再等待：
         *   1. 队列里有了帧 —— 正常情况，继续往下解码；
         *   2. 音频流已经被关闭（sampq.pktq->abort_request 为真，发生在重连或者停止的时候）——
         *      此时再等也不会有帧送来，必须立刻退出，否则会白等半个缓冲的时间。
         *      下面第二个条件是后来补上的；没有它时，重连关闭音频流之后，本线程每次都会空等到超时。
         *
         * 超时判断：从进入 fill_audio 的时刻（audio_callback_time）算起，等待时间超过了
         * “音频缓冲播放时长的一半”，就放弃等待并返回 -1（调用方输出静音）。
         *   1000000LL * audio_hw_buf_size / bytes_per_sec 是音频缓冲里的数据能播放多少微秒。
         *   取一半是为了留出余量：再等下去，音频设备就要断粮了。
         *
         * av_usleep(1000)：每次睡 1 毫秒再看一眼队列。不写成死循环轮询，是为了不占满 CPU。
         * 注意 Windows 上一次 Sleep(1) 实际可能是 1 到 15 毫秒不等，所以真实的等待时间
         * 可能比计算值长一些，这也是这个循环不能放在界面线程里的原因之一。
         */
        while (frame_queue_nb_remaining(&is->sampq) == 0 && !is->sampq.pktq->abort_request) {
            if ((av_gettime_relative() - is->audio_callback_time) > 1000000LL * is->audio_hw_buf_size / is->audio_tgt.bytes_per_sec / 2)
                return -1;      /* 等待超时：这一轮没有声音可给，返回后输出静音 */
            av_usleep(1000);
        }
        /* 队列为空且音频流已关闭、或者等待后仍然没有帧：peek 返回 NULL，同样按“没有数据”处理 */
        if (!(af = frame_queue_peek_readable(&is->sampq)))
            return -1;
        /* 取走这一帧，队列的读位置向后移动 */
        frame_queue_next(&is->sampq);
    } while (af->serial != is->audioq.serial);   /* 跳过属于上一次连接（或跳转之前）的旧数据 */

    data_size = av_samples_get_buffer_size(NULL, af->frame->ch_layout.nb_channels,
                                           af->frame->nb_samples,
                                           af->frame->format, 1);

    /* 询问 synchronize_audio：为了配合主时钟，这一块声音应该输出多少个采样 */
    wanted_nb_samples = synchronize_audio(is, af->frame->nb_samples);

    if (af->frame->format        != is->audio_src.fmt            ||
        av_channel_layout_compare(&af->frame->ch_layout, &is->audio_src.ch_layout) ||
        af->frame->sample_rate   != is->audio_src.freq           ||
        (wanted_nb_samples       != af->frame->nb_samples && !is->swr_ctx)) {
        int ret;
        swr_free(&is->swr_ctx);
        ret = swr_alloc_set_opts2(&is->swr_ctx,
                            &is->audio_tgt.ch_layout, is->audio_tgt.fmt, is->audio_tgt.freq,
                            &af->frame->ch_layout, af->frame->format, af->frame->sample_rate,
                            0, NULL);
        if (ret < 0 || swr_init(is->swr_ctx) < 0) {
            av_log(NULL, AV_LOG_ERROR,
                   "Cannot create sample rate converter for conversion of %d Hz %s %d channels to %d Hz %s %d channels!\n",
                    af->frame->sample_rate, av_get_sample_fmt_name(af->frame->format), af->frame->ch_layout.nb_channels,
                    is->audio_tgt.freq, av_get_sample_fmt_name(is->audio_tgt.fmt), is->audio_tgt.ch_layout.nb_channels);
            swr_free(&is->swr_ctx);
            return -1;
        }
        if (av_channel_layout_copy(&is->audio_src.ch_layout, &af->frame->ch_layout) < 0)
            return -1;
        is->audio_src.freq = af->frame->sample_rate;
        is->audio_src.fmt = af->frame->format;
    }

    if (is->swr_ctx) {
        const uint8_t **in = (const uint8_t **)af->frame->extended_data;
        uint8_t **out = &is->audio_buf1;
        int out_count = (int64_t)wanted_nb_samples * is->audio_tgt.freq / af->frame->sample_rate + 256;
        int out_size  = av_samples_get_buffer_size(NULL, is->audio_tgt.ch_layout.nb_channels, out_count, is->audio_tgt.fmt, 0);
        int len2;
        if (out_size < 0) {
            av_log(NULL, AV_LOG_ERROR, "av_samples_get_buffer_size() failed\n");
            return -1;
        }
        if (wanted_nb_samples != af->frame->nb_samples) {
            /*
             * 需要的采样数与解码出来的不同：让重采样器“变长”或者“变短”这一块声音。
             * 例如原来 1024 个采样需要变成 1100 个：多出来的 76 个不是复制得到的，
             * 而是用重采样算法在时间轴上拉伸出来的，音调基本不变，只是这一块声音的播放时间变长了一点。
             */
            if (swr_set_compensation(is->swr_ctx, (wanted_nb_samples - af->frame->nb_samples) * is->audio_tgt.freq / af->frame->sample_rate,
                                        wanted_nb_samples * is->audio_tgt.freq / af->frame->sample_rate) < 0) {
                av_log(NULL, AV_LOG_ERROR, "swr_set_compensation() failed\n");
                return -1;
            }
        }
        av_fast_malloc(&is->audio_buf1, &is->audio_buf1_size, out_size);
        if (!is->audio_buf1)
            return AVERROR(ENOMEM);
        len2 = swr_convert(is->swr_ctx, out, out_count, in, af->frame->nb_samples);
        if (len2 < 0) {
            av_log(NULL, AV_LOG_ERROR, "swr_convert() failed\n");
            return -1;
        }
        if (len2 == out_count) {
            av_log(NULL, AV_LOG_WARNING, "audio buffer is probably too small\n");
            if (swr_init(is->swr_ctx) < 0)
                swr_free(&is->swr_ctx);
        }
        is->audio_buf = is->audio_buf1;
        resampled_data_size = len2 * is->audio_tgt.ch_layout.nb_channels * av_get_bytes_per_sample(is->audio_tgt.fmt);
    } else {
        is->audio_buf = af->frame->data[0];
        resampled_data_size = data_size;
    }

    /*
     * 更新音频时钟的“对表依据”。
     * audio_clock 的含义是：“这一块声音的末尾”对应视频的第几秒。
     * 用本帧的时间戳加上本帧的时长（采样数 / 采样率）得到，因为本函数返回后，这一块声音马上就要被交给音频设备。
     * 注意这里只是记下数值，真正对表是在 fill_audio 里进行的，因为只有那里知道声音被交给设备的确切时刻。
     */
    if (!isnan(af->pts))
        is->audio_clock = af->pts + (double) af->frame->nb_samples / af->frame->sample_rate;
    else
        is->audio_clock = NAN;
    is->audio_clock_serial = af->serial;
    return resampled_data_size;
}

/* 按音量把 16 位采样写入输出，替代 ffplay 里的 SDL_MixAudioFormat */
static void mix_audio(int16_t *dst, const int16_t *src, int len, int volume)
{
    int i, nb_samples = len / sizeof(int16_t);

    for (i = 0; i < nb_samples; i++) {
        int sample = (src[i] * volume + AUDIO_VOLUME_MAX / 2) / AUDIO_VOLUME_MAX;
        dst[i] = av_clip(sample, INT16_MIN, INT16_MAX);
    }
}

/* 读取当前倍速 */
static double get_playback_speed(FFPlayCore *is)
{
    double speed;

    ff_mutex_lock(&is->speed_lock);
    speed = is->playback_speed;
    ff_mutex_unlock(&is->speed_lock);
    return speed;
}

/*
 * 倍速取样：按倍速从 is->audio_buf 里取数据写入 stream，最多 frames 帧。
 * 第 n 个输出采样取自缓冲里的第 audio_speed_pos + n * speed 帧（小数位置做线性插值），
 * 所以倍速大于 1 时跳过一部分采样，小于 1 时在采样之间插值，音调保持不变。
 * 返回实际写入的帧数；缓冲用完时把 audio_buf_index 置到末尾，并把没用完的取样位置带到下一个缓冲。
 */
static int write_speed(FFPlayCore *is, uint8_t *stream, int frames, double speed)
{
    const int frame_size = is->audio_tgt.frame_size;
    const int channels = is->audio_tgt.ch_layout.nb_channels;
    const int total = (int)(is->audio_buf_size / frame_size);
    const int first = is->audio_buf_index / frame_size;
    const int16_t *src = (const int16_t *)is->audio_buf;
    const int volume = is->muted ? 0 : is->audio_volume;
    double pos = is->audio_speed_pos;
    int n = 0;

    for (; n < frames; n++) {
        const int i = first + (int)pos;
        int c;

        /* 当前缓冲里的采样已经用完 */
        if (i >= total)
            break;

        /* 线性插值到小数位置 pos；缓冲的最后一帧没有后一帧可以插值，直接使用 */
        {
            const int j = (i + 1 < total) ? i + 1 : i;
            const double frac = pos - (int)pos;
            for (c = 0; c < channels; c++) {
                const int32_t sample = (int32_t)(src[i * channels + c] * (1.0 - frac) + src[j * channels + c] * frac);
                ((int16_t *)stream)[n * channels + c] = av_clip((int)(sample * volume / AUDIO_VOLUME_MAX), INT16_MIN, INT16_MAX);
            }
        }
        pos += speed;
    }

    if (n < frames) {
        /* 缓冲用完：把没用到的取样位置带到下一个缓冲的开头 */
        is->audio_buf_index = is->audio_buf_size;
        is->audio_speed_pos = first + pos - total;
    } else {
        /* 写满了本次要求的数据量：记住下次从缓冲的哪一帧继续 */
        is->audio_buf_index += (int)pos * frame_size;
        is->audio_speed_pos = pos - (int)pos;
    }
    return n;
}

/*
 * 向音频设备提供数据，对应 ffplay 的 sdl_audio_callback()。由音频输出线程调用。
 */
static void fill_audio(FFPlayCore *is, uint8_t *stream, int len)
{
    int audio_size, len1;

    is->audio_callback_time = av_gettime_relative();

    const double speed = get_playback_speed(is);
    /* 倍速发生变化时，取样位置从头开始 */
    if (speed != is->audio_speed_last) {
        is->audio_speed_pos = 0;
        is->audio_speed_last = speed;
    }

    while (len > 0) {
        if (is->audio_buf_index >= (int)is->audio_buf_size) {
           audio_size = audio_decode_frame(is);
           if (audio_size < 0) {
                /* 出错时输出静音 */
               is->audio_buf = NULL;
               is->audio_buf_size = AUDIO_MIN_BUFFER_SIZE / is->audio_tgt.frame_size * is->audio_tgt.frame_size;
           } else {
               is->audio_buf_size = audio_size;
           }
           is->audio_buf_index = 0;
        }
        if (speed != 1.0 && is->audio_buf) {
            /* 倍速：按倍速从缓冲里取样，每次输出整帧 */
            const int frame_size = is->audio_tgt.frame_size;
            const int frames = len / frame_size;
            const int bytes = write_speed(is, stream, frames, speed) * frame_size;
            len -= bytes;
            stream += bytes;
            /* 剩余的长度不足一帧，或者缓冲已经用完：前者填静音，后者继续解码下一块 */
            if (is->audio_buf_index < (int)is->audio_buf_size)
                break;
            continue;
        }
        len1 = is->audio_buf_size - is->audio_buf_index;
        if (len1 > len)
            len1 = len;
        if (!is->muted && is->audio_buf && is->audio_volume == AUDIO_VOLUME_MAX)
            memcpy(stream, (uint8_t *)is->audio_buf + is->audio_buf_index, len1);
        else {
            memset(stream, 0, len1);
            if (!is->muted && is->audio_buf)
                mix_audio((int16_t *)stream, (const int16_t *)(is->audio_buf + is->audio_buf_index), len1, is->audio_volume);
        }
        len -= len1;
        stream += len1;
        is->audio_buf_index += len1;
    }
    is->audio_write_buf_size = is->audio_buf_size - is->audio_buf_index;
    /* 剩余不足一帧的长度填静音 */
    if (len > 0)
        memset(stream, 0, len);
    /*
     * 【对音频时钟对表】这一段是音频时钟得以成立的关键。
     *
     is->audio_clock 是“交给设备的声音末尾”在视频里的位置（秒）。但设备并不是在最后一刻才播放它：
     声音先进设备的缓冲，再由设备按固定的速度播放。交出去的数据越多，排在上面的声音就越多，
     “此刻扬声器真正播放到的位置”就比 audio_clock 越靠前（数字更小）。
     所以：播放位置 = audio_clock - 缓冲里还没播放的数据量 / 每秒字节数
     其中“还没播放的数据量”估计为：设备内部缓冲（2 个周期，按倍速折算）+ 本次没有用完的部分。
     audio_write_buf_size 就是 audio_buf 里还没交给设备的部分。
     *
     * 对表时刻用 audio_callback_time（进入 fill_audio 的时刻），而不是“现在”，
     * 因为计算的是“声音被交出去那一刻”的播放位置。
     * 对表之后，音频时钟就按本地时间自动往前走，和扬声器的播放进度保持一致。
     * 最后让外部时钟跟随音频时钟。
     */
    /* 假设音频设备内部保留两个周期的数据；倍速时缓冲里的数据只需要 1/speed 的时间就能播完 */
    if (!isnan(is->audio_clock)) {
        set_clock_at(&is->audclk, is->audio_clock - (double)(2 * is->audio_hw_buf_size * speed + is->audio_write_buf_size) / is->audio_tgt.bytes_per_sec, is->audio_clock_serial, is->audio_callback_time / 1000000.0);
        sync_clock_to_slave(&is->extclk, &is->audclk);
    }
}

/* 按解码器给出的参数确定输出格式（16 位有符号整型 PCM），并通知调用方打开音频设备 */
static int audio_open(FFPlayCore *is, AVChannelLayout *wanted_channel_layout, int wanted_sample_rate)
{
    int wanted_nb_channels = wanted_channel_layout->nb_channels;

    if (wanted_channel_layout->order != AV_CHANNEL_ORDER_NATIVE) {
        av_channel_layout_uninit(wanted_channel_layout);
        av_channel_layout_default(wanted_channel_layout, wanted_nb_channels);
    }
    wanted_nb_channels = wanted_channel_layout->nb_channels;
    if (wanted_sample_rate <= 0 || wanted_nb_channels <= 0) {
        av_log(NULL, AV_LOG_ERROR, "Invalid sample rate or channel count!\n");
        return -1;
    }

    is->audio_tgt.fmt = AV_SAMPLE_FMT_S16;
    is->audio_tgt.freq = wanted_sample_rate;
    if (av_channel_layout_copy(&is->audio_tgt.ch_layout, wanted_channel_layout) < 0)
        return -1;
    is->audio_tgt.frame_size = av_samples_get_buffer_size(NULL, is->audio_tgt.ch_layout.nb_channels, 1, is->audio_tgt.fmt, 1);
    is->audio_tgt.bytes_per_sec = av_samples_get_buffer_size(NULL, is->audio_tgt.ch_layout.nb_channels, is->audio_tgt.freq, is->audio_tgt.fmt, 1);
    if (is->audio_tgt.bytes_per_sec <= 0 || is->audio_tgt.frame_size <= 0) {
        av_log(NULL, AV_LOG_ERROR, "av_samples_get_buffer_size failed\n");
        return -1;
    }

    /* 缓冲大小：保证回调频率不超过 AUDIO_MAX_CALLBACKS_PER_SEC，同时不低于 AUDIO_MIN_BUFFER_SIZE */
    is->audio_hw_buf_size = FFMAX(AUDIO_MIN_BUFFER_SIZE, 2 << av_log2(wanted_sample_rate / AUDIO_MAX_CALLBACKS_PER_SEC)) * is->audio_tgt.frame_size;

    if (!is->callbacks.audio_open)
        return -1;
    return is->callbacks.audio_open(is->callbacks.opaque, is->audio_tgt.freq, is->audio_tgt.ch_layout.nb_channels);
}

static int audio_start(FFPlayCore *is)
{
    AVChannelLayout ch_layout = { 0 };
    int ret = av_channel_layout_copy(&ch_layout, &is->audio_filter_src.ch_layout);

    if (ret >= 0)
        ret = audio_open(is, &ch_layout, is->audio_filter_src.freq);
    av_channel_layout_uninit(&ch_layout);
    if (ret < 0)
        return ret;
    is->audio_src = is->audio_tgt;
    is->audio_buf_size  = 0;
    is->audio_buf_index = 0;

    /* 初始化平均值滤波器 */
    is->audio_diff_avg_coef  = exp(log(0.01) / AUDIO_DIFF_AVG_NB);
    is->audio_diff_avg_count = 0;
    /* 由于无法精确得知音频缓冲的填充程度，只有超过该阈值时才修正同步 */
    is->audio_diff_threshold = (double)(is->audio_hw_buf_size) / is->audio_tgt.bytes_per_sec;

    return 0;
}

static int audio_thread(void *arg)
{
    FFPlayCore *is = arg;
    AVFrame *frame = av_frame_alloc();
    Frame *af;
    int got_frame = 0;
    AVRational tb;
    int ret = 0;

    if (!frame)
        return AVERROR(ENOMEM);

    do {
        if ((got_frame = decoder_decode_frame(&is->auddec, frame)) < 0)
            goto the_end;

        if (got_frame) {
            tb = (AVRational){ 1, frame->sample_rate };

            if (!(af = frame_queue_peek_writable(&is->sampq)))
                goto the_end;

            af->pts = (frame->pts == AV_NOPTS_VALUE) ? NAN : frame->pts * av_q2d(tb);
            af->serial = is->auddec.pkt_serial;
            af->duration = av_q2d((AVRational){ frame->nb_samples, frame->sample_rate });

            av_frame_move_ref(af->frame, frame);
            frame_queue_push(&is->sampq);
        }
    } while (ret >= 0 || ret == AVERROR(EAGAIN) || ret == AVERROR_EOF);
 the_end:
    av_frame_free(&frame);
    return ret;
}

static int decoder_start(Decoder *d, int (*fn)(void *), void *arg)
{
    return ff_thread_create(&d->decoder_tid, fn, arg);
}


/* ---------------- 打开与关闭 ---------------- */

/*
 * 关闭一路流（音频或视频）：
 *   1. decoder_abort 把对应的包队列标记为“已中止”，并唤醒可能在等待的线程；
 *   2. 等待解码线程退出。解码线程发现队列中止后不再解码，随即结束；
 *   3. 释放解码器和这一路流用到的转换器、缓冲区；
 *   4. 把该流标记为不存在（video_stream 或 audio_stream 置为 -1），
 *      之后内核按“没有这一路流”继续工作，例如没有音频时改用外部时钟做同步。
 */
static void stream_component_close(FFPlayCore *is, int stream_index);

static int stream_component_open(FFPlayCore *is, int stream_index)
{
    AVFormatContext *ic = is->ic;
    AVCodecContext *avctx;
    const AVCodec *codec;
    AVDictionary *opts = NULL;
    int ret = 0;

    if (stream_index < 0 || stream_index >= ic->nb_streams)
        return -1;

    avctx = avcodec_alloc_context3(NULL);
    if (!avctx)
        return AVERROR(ENOMEM);

    ret = avcodec_parameters_to_context(avctx, ic->streams[stream_index]->codecpar);
    if (ret < 0)
        goto fail;
    avctx->pkt_timebase = ic->streams[stream_index]->time_base;

    codec = avcodec_find_decoder(avctx->codec_id);
    if (!codec) {
        av_log(NULL, AV_LOG_WARNING, "No decoder could be found for codec %s\n", avcodec_get_name(avctx->codec_id));
        ret = AVERROR_DECODER_NOT_FOUND;
        goto fail;
    }

    avctx->codec_id = codec->id;

    av_dict_set(&opts, "threads", "auto", 0);
    av_dict_set(&opts, "flags", "+copy_opaque", 0);

    if ((ret = avcodec_open2(avctx, codec, &opts)) < 0)
        goto fail;

    is->eof = 0;
    ic->streams[stream_index]->discard = AVDISCARD_DEFAULT;
    switch (avctx->codec_type) {
    case AVMEDIA_TYPE_AUDIO:
        is->audio_filter_src.freq = avctx->sample_rate;
        ret = av_channel_layout_copy(&is->audio_filter_src.ch_layout, &avctx->ch_layout);
        if (ret < 0)
            goto fail;
        is->audio_filter_src.fmt = avctx->sample_fmt;

        is->audio_stream = stream_index;

        if ((ret = decoder_init(&is->auddec, avctx, &is->audioq, is->continue_read_thread)) < 0)
            goto fail;
        if (is->ic->iformat->flags & AVFMT_NOTIMESTAMPS) {
            is->auddec.start_pts = ic->streams[stream_index]->start_time;
            is->auddec.start_pts_tb = ic->streams[stream_index]->time_base;
        }
        /* audio_start 会重新设置音频输出参数和临时缓冲，可能正被音频线程使用 */
        ff_mutex_lock(&is->audio_lock);
        ret = audio_start(is);
        ff_mutex_unlock(&is->audio_lock);
        if (ret < 0 || decoder_start(&is->auddec, audio_thread, is) < 0)
            stream_component_close(is, stream_index);
        else
            is->audio_st = ic->streams[stream_index];
        break;
    case AVMEDIA_TYPE_VIDEO:
        is->video_stream = stream_index;
        is->video_st = ic->streams[stream_index];

        if ((ret = decoder_init(&is->viddec, avctx, &is->videoq, is->continue_read_thread)) < 0)
            goto fail;
        if ((ret = decoder_start(&is->viddec, video_thread, is)) < 0)
            goto fail;
        is->queue_attachments_req = 1;
        break;
    default:
        avcodec_free_context(&avctx);
        break;
    }
    goto out;

fail:
    avcodec_free_context(&avctx);
out:
    av_dict_free(&opts);

    return ret;
}

static void stream_component_close(FFPlayCore *is, int stream_index)
{
    AVFormatContext *ic = is->ic;
    AVCodecParameters *codecpar;

    if (stream_index < 0 || stream_index >= ic->nb_streams)
        return;
    codecpar = ic->streams[stream_index]->codecpar;

    switch (codecpar->codec_type) {
    case AVMEDIA_TYPE_AUDIO:
        decoder_abort(&is->auddec, &is->sampq);
        ff_thread_join(&is->auddec.decoder_tid);
        /* 下面释放的资源可能正被音频线程使用 */
        ff_mutex_lock(&is->audio_lock);
        decoder_destroy(&is->auddec);
        swr_free(&is->swr_ctx);
        av_freep(&is->audio_buf1);
        is->audio_buf1_size = 0;
        is->audio_buf = NULL;
        av_channel_layout_uninit(&is->audio_src.ch_layout);
        av_channel_layout_uninit(&is->audio_tgt.ch_layout);
        av_channel_layout_uninit(&is->audio_filter_src.ch_layout);
        ff_mutex_unlock(&is->audio_lock);
        break;
    case AVMEDIA_TYPE_VIDEO:
        decoder_abort(&is->viddec, &is->pictq);
        ff_thread_join(&is->viddec.decoder_tid);
        decoder_destroy(&is->viddec);
        break;
    default:
        break;
    }

    ic->streams[stream_index]->discard = AVDISCARD_ALL;
    switch (codecpar->codec_type) {
    case AVMEDIA_TYPE_AUDIO:
        is->audio_st = NULL;
        is->audio_stream = -1;
        break;
    case AVMEDIA_TYPE_VIDEO:
        is->video_st = NULL;
        is->video_stream = -1;
        break;
    default:
        break;
    }
}

/*
 * 关闭一路流并释放内核的全部资源。
 *
 * 界面上的“刷新”和“停止”最终都会走到这里（刷新是先关闭、再用同一个地址重新创建内核），
 * 也就是把这一路流彻底断开，而不是只丢弃旧画面。断开的顺序是：
 *   1. 置位中止标志并等待读线程退出。读线程如果正阻塞在 av_read_frame 的网络读取上，
 *      中止标志通过 decode_interrupt_cb 传给 libavformat，使读取立即返回；
 *   2. 关闭音频流和视频流：中止各自的包队列和帧队列、等待解码线程退出、释放解码器，
 *      具体见 stream_component_close；
 *   3. avformat_close_input 关闭输入，断开与文件或流媒体服务器的网络连接
 *      （RTSP 会向服务器发送 TEARDOWN 请求）；
 *   4. 释放队列中缓冲的数据包、解码后的帧以及实例本身。
 * 函数返回时，这个实例相关的所有线程都已经结束。
 */
static void stream_close(FFPlayCore *is)
{
    /* 先让读线程退出 */
    is->abort_request = 1;
    /* 读线程可能正在等重连间隔或者等队列腾出空间，唤醒它，让它立刻看到关闭请求 */
    ff_cond_signal(is->continue_read_thread);
    ff_thread_join(&is->read_tid);

    /* 关闭各个流 */
    if (is->audio_stream >= 0)
        stream_component_close(is, is->audio_stream);
    if (is->video_stream >= 0)
        stream_component_close(is, is->video_stream);

    avformat_close_input(&is->ic);

    packet_queue_destroy(&is->videoq);
    packet_queue_destroy(&is->audioq);

    frame_queue_destroy(&is->pictq);
    frame_queue_destroy(&is->sampq);

    sws_freeContext(is->sws_ctx);
    av_freep(&is->filename);
    av_dict_free(&is->format_options);
    av_freep(&is->continue_read_thread);
    av_free(is);
}

static int decode_interrupt_cb(void *ctx)
{
    FFPlayCore *is = ctx;
    return is->abort_request;
}

static int stream_has_enough_packets(AVStream *st, int stream_id, PacketQueue *queue)
{
    return stream_id < 0 ||
           queue->abort_request ||
           (st->disposition & AV_DISPOSITION_ATTACHED_PIC) ||
           queue->nb_packets > MIN_FRAMES && (!queue->duration || av_q2d(st->time_base) * queue->duration > 1.0);
}

static int is_realtime(AVFormatContext *s)
{
    if (   !strcmp(s->iformat->name, "rtp")
        || !strcmp(s->iformat->name, "rtsp")
        || !strcmp(s->iformat->name, "sdp"))
        return 1;

    if (s->pb && (   !strncmp(s->url, "rtp:", 4)
                 || !strncmp(s->url, "udp:", 4)))
        return 1;
    return 0;
}

/* ---------------- 读线程 ---------------- */

/* ---------------- 读线程：建立连接、读数据、断线重连 ---------------- */

/* 记录最近一次失败的原因。连接失败时先不报告给调用方，等重连次数用完再报告 */
static void store_error(FFPlayCore *is, const char *what, int err)
{
    char errstr[AV_ERROR_MAX_STRING_SIZE] = { 0 };

    av_strerror(err, errstr, sizeof(errstr));
    snprintf(is->error_text, sizeof(is->error_text), "%s: %s (%d)", what, errstr, err);
    av_log(NULL, AV_LOG_ERROR, "%s\n", is->error_text);
}

static void notify_state(FFPlayCore *is, int state, int attempt)
{
    if (is->callbacks.on_state)
        is->callbacks.on_state(is->callbacks.opaque, state, attempt);
}

/* 等待一段时间，等待期间可以被关闭请求打断。返回 -1 表示收到了关闭请求 */
static int wait_ms(FFPlayCore *is, int ms)
{
    ff_mutex mutex;
    /* 用 FFmpeg 提供的单调时钟（微秒）计算截止时刻，Windows、Linux 通用 */
    int64_t deadline = av_gettime_relative() + (int64_t)ms * 1000;

    ff_mutex_init(&mutex);

    /* 分成不超过 50 毫秒的小段来等：关闭请求可能在读线程还没开始等待时才发出，
     * 那时的唤醒信号会丢失，分段等待可以保证关闭请求最迟 50 毫秒内被看到 */
    for (;;) {
        int64_t now = av_gettime_relative();
        int64_t remain_ms;

        if (is->abort_request || now >= deadline)
            break;
        remain_ms = (deadline - now) / 1000;
        if (remain_ms > 50)
            remain_ms = 50;

        ff_mutex_lock(&mutex);
        ff_cond_wait(is->continue_read_thread, &mutex, (int)remain_ms);
        ff_mutex_unlock(&mutex);
    }
    return is->abort_request ? -1 : 0;
}

/* 断开当前连接：先关闭音频流和视频流，再断开与对方的连接 */
static void close_input(FFPlayCore *is)
{
    if (is->audio_stream >= 0)
        stream_component_close(is, is->audio_stream);
    if (is->video_stream >= 0)
        stream_component_close(is, is->video_stream);
    avformat_close_input(&is->ic);
}

/*
 * 第一步：建立连接并读取流信息。成功返回 0；失败返回负值，原因写入 error_text。
 * 每次重连都会重新执行一遍，传给 libavformat 的参数也会重新准备。
 */
static int open_input(FFPlayCore *is)
{
    AVFormatContext *ic = NULL;
    AVDictionary *options = NULL;
    int err, i;

    av_dict_copy(&options, is->format_options, 0);
    if (!av_dict_get(options, "scan_all_pmts", NULL, AV_DICT_MATCH_CASE))
        av_dict_set(&options, "scan_all_pmts", "1", AV_DICT_DONT_OVERWRITE);

    /* 先自己分配上下文，把中止回调登记进去。断网时连接和读取都会卡住（要等到超时才返回），
     * 有了回调，关闭请求（abort_request）才能让卡住的网络操作立即返回，
     * 界面线程执行停止、刷新、关闭窗口时才不会被它们拖住 */
    ic = avformat_alloc_context();
    if (!ic) {
        av_dict_free(&options);
        store_error(is, "Could not allocate context", AVERROR(ENOMEM));
        return -1;
    }
    ic->interrupt_callback.callback = decode_interrupt_cb;
    ic->interrupt_callback.opaque = is;

    err = avformat_open_input(&ic, is->filename, NULL, &options);
    av_dict_free(&options);
    if (err < 0 || !ic) {
        store_error(is, "Could not open input", err < 0 ? err : AVERROR(EIO));
        return -1;
    }
    is->ic = ic;

    err = avformat_find_stream_info(ic, NULL);
    if (err < 0) {
        store_error(is, "Could not find codec parameters", err);
        avformat_close_input(&is->ic);
        return -1;
    }

    if (ic->pb)
        ic->pb->eof_reached = 0; // FIXME hack, ffplay maybe should not use avio_feof() to test for the end

    if (is->seek_by_bytes < 0)
        is->seek_by_bytes = !(ic->iformat->flags & AVFMT_NO_BYTE_SEEK) &&
                            !!(ic->iformat->flags & AVFMT_TS_DISCONT) &&
                            strcmp("ogg", ic->iformat->name);

    is->max_frame_duration = (ic->iformat->flags & AVFMT_TS_DISCONT) ? 10.0 : 3600.0;
    is->realtime = is_realtime(ic);
    is->duration = ic->duration != AV_NOPTS_VALUE ? ic->duration : -1;

    for (i = 0; i < ic->nb_streams; i++)
        ic->streams[i]->discard = AVDISCARD_ALL;

    return 0;
}

/* 第二步：挑选视频流和音频流，打开解码器。成功返回 0，一路流都没有打开时返回负值 */
static int open_components(FFPlayCore *is)
{
    AVFormatContext *ic = is->ic;
    int st_index[AVMEDIA_TYPE_NB];
    int ret = -1;

    st_index[AVMEDIA_TYPE_VIDEO] =
        av_find_best_stream(ic, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
    st_index[AVMEDIA_TYPE_AUDIO] =
        av_find_best_stream(ic, AVMEDIA_TYPE_AUDIO,
                            -1,
                            st_index[AVMEDIA_TYPE_VIDEO],
                            NULL, 0);

    /* 打开各个流 */
    if (st_index[AVMEDIA_TYPE_AUDIO] >= 0)
        stream_component_open(is, st_index[AVMEDIA_TYPE_AUDIO]);

    if (st_index[AVMEDIA_TYPE_VIDEO] >= 0)
        ret = stream_component_open(is, st_index[AVMEDIA_TYPE_VIDEO]);

    if (is->video_stream < 0 && is->audio_stream < 0) {
        store_error(is, "Failed to open file or configure filtergraph", AVERROR_STREAM_NOT_FOUND);
        return -1;
    }

    return 0;
}

/*
 * 读线程：负责建立连接，并持续把数据流交给解码线程。
 *
 * 一次完整的连接过程如下（刷新或者重连时都会从头再走一遍）：
 *   1. open_input：打开文件，或者连接流媒体服务器并完成握手
 *      （RTSP 的 OPTIONS / DESCRIBE / SETUP / PLAY），然后读取一小段数据确定编码参数；
 *   2. open_components：挑选视频流和音频流，打开各自的解码器并启动解码线程；
 *   3. 通知调用方媒体已经打开（on_ready），此时时长等信息可以读取；
 *   4. 进入主循环：av_read_frame 读取数据包，按类型放进视频或音频的包队列，
 *      由解码线程取走。队列里的数据足够多时暂停读取 10 毫秒，避免无限占用内存；
 *   5. 收到关闭请求（stream_close）时退出循环。
 *
 * 自动重连的规则：
 *   - 连接失败：等待 reconnect_interval_ms 毫秒后重试，最多 reconnect_attempts 次；
 *   - 直播流播放中途断线（读到结尾，或者连续 5 秒读不到任何数据包）：断开后按同样的规则重连；
 *   - 收到过数据包之后，剩余的重连次数恢复为 reconnect_attempts；
 *   - 次数用完：通过 on_error 报告最后一次失败的原因，状态变为 FFPLAY_STATE_ERROR。
 *
 * 第一帧画面要等步骤 2 之后，由视频解码线程解码出来才会出现，在这之前界面显示“缓冲中”。
 */
static int read_thread(void *arg)
{
    FFPlayCore *is = arg;
    AVFormatContext *ic;
    AVPacket *pkt = NULL;
    ff_mutex wait_mutex;
    int ret;
    int connected = 0;                      /* 当前是否保持着连接 */
    int got_packet = 0;                     /* 本次连接期间是否读到过数据包 */
    int reconnect_left = is->reconnect_attempts; /* 剩余的重连次数 */

    pkt = av_packet_alloc();
    if (!pkt) {
        store_error(is, "Could not allocate packet", AVERROR(ENOMEM));
        goto give_up;
    }
    is->eof = 0;
    is->eof_reported = 0;
    ff_mutex_init(&wait_mutex);

    for (;;) {
        if (is->abort_request)
            break;

        /* ---------- 还没有连接：建立连接，失败时重连 ---------- */
        if (!connected) {
            const int attempt = is->reconnect_attempts - reconnect_left;

            notify_state(is, attempt ? FFPLAY_STATE_RECONNECTING : FFPLAY_STATE_CONNECTING, attempt);

            if (open_input(is) < 0 || open_components(is) < 0) {
                /* 还有重连机会：等待一段时间后回到循环开头重新连接 */
                if (reconnect_left > 0) {
                    reconnect_left--;
                    if (wait_ms(is, is->reconnect_interval_ms) < 0)
                        break;
                    continue;
                }
                /* 次数已用完：报告错误并放弃 */
                if (is->callbacks.on_error)
                    is->callbacks.on_error(is->callbacks.opaque, is->error_text);
                notify_state(is, FFPLAY_STATE_ERROR, 0);
                break;
            }

            connected = 1;
            got_packet = 0;
            is->last_packet_time = av_gettime_relative();
            if (is->infinite_buffer < 0 && is->realtime)
                is->infinite_buffer = 1;

            if (is->callbacks.on_ready)
                is->callbacks.on_ready(is->callbacks.opaque);
            notify_state(is, FFPLAY_STATE_PLAYING, 0);
        }

        ic = is->ic;

        /* ---------- 已经连接：持续读取数据 ---------- */
        if (is->paused != is->last_paused) {
            is->last_paused = is->paused;
            if (is->paused)
                is->read_pause_return = av_read_pause(ic);
            else
                av_read_play(ic);
        }
        if (is->paused && !strcmp(ic->iformat->name, "rtsp")) {
            /* 等待 10 毫秒，避免连续取包 */
            av_usleep(10 * 1000);
            continue;
        }
        if (is->seek_req) {
            int64_t seek_target = is->seek_pos;
            int64_t seek_min    = is->seek_rel > 0 ? seek_target - is->seek_rel + 2: INT64_MIN;
            int64_t seek_max    = is->seek_rel < 0 ? seek_target - is->seek_rel - 2: INT64_MAX;

            ret = avformat_seek_file(is->ic, -1, seek_min, seek_target, seek_max, is->seek_flags);
            if (ret < 0) {
                av_log(NULL, AV_LOG_ERROR, "%s: error while seeking\n", is->ic->url);
            } else {
                if (is->audio_stream >= 0)
                    packet_queue_flush(&is->audioq);
                if (is->video_stream >= 0)
                    packet_queue_flush(&is->videoq);
                if (is->seek_flags & AVSEEK_FLAG_BYTE) {
                   set_clock(&is->extclk, NAN, 0);
                } else {
                   set_clock(&is->extclk, seek_target / (double)AV_TIME_BASE, 0);
                }
            }
            is->seek_req = 0;
            is->queue_attachments_req = 1;
            is->eof = 0;
            is->eof_reported = 0;
            if (is->paused)
                step_to_next_frame(is);
        }
        if (is->queue_attachments_req) {
            if (is->video_st && is->video_st->disposition & AV_DISPOSITION_ATTACHED_PIC) {
                if ((ret = av_packet_ref(pkt, &is->video_st->attached_pic)) < 0)
                    break;
                packet_queue_put(&is->videoq, pkt);
                packet_queue_put_nullpacket(&is->videoq, pkt, is->video_stream);
            }
            is->queue_attachments_req = 0;
        }

        /* 队列已满时不需要继续读取 */
        if (is->infinite_buffer < 1 &&
              (is->audioq.size + is->videoq.size > MAX_QUEUE_SIZE ||
                (stream_has_enough_packets(is->audio_st, is->audio_stream, &is->audioq) &&
                 stream_has_enough_packets(is->video_st, is->video_stream, &is->videoq)))) {
            /* 等待 10 毫秒 */
            ff_mutex_lock(&wait_mutex);
            ff_cond_wait(is->continue_read_thread, &wait_mutex, 10);
            ff_mutex_unlock(&wait_mutex);
            continue;
        }
        if (!is->paused &&
            (!is->audio_st || (is->auddec.finished == is->audioq.serial && frame_queue_nb_remaining(&is->sampq) == 0)) &&
            (!is->video_st || (is->viddec.finished == is->videoq.serial && frame_queue_nb_remaining(&is->pictq) == 0))) {
            if (is->loop != 1 && (!is->loop || --is->loop)) {
                stream_seek(is, 0, 0, 0);
            } else if (!is->eof_reported) {
                is->eof_reported = 1;
                if (is->callbacks.on_eof)
                    is->callbacks.on_eof(is->callbacks.opaque);
            }
        }
        ret = av_read_frame(ic, pkt);
        if (ret >= 0) {
            is->eof = 0;
            /* 读到了数据：这次连接是有效的，剩余的重连次数恢复为配置值 */
            got_packet = 1;
            is->last_packet_time = av_gettime_relative();
            reconnect_left = is->reconnect_attempts;

            /* 把数据包放进对应流的队列，其余的丢弃 */
            if (pkt->stream_index == is->audio_stream) {
                packet_queue_put(&is->audioq, pkt);
            } else if (pkt->stream_index == is->video_stream &&
                       !(is->video_st->disposition & AV_DISPOSITION_ATTACHED_PIC)) {
                packet_queue_put(&is->videoq, pkt);
            } else {
                av_packet_unref(pkt);
            }
            continue;
        }

        /* ---------- 读取出错：判断是播放到结尾，还是直播流断线 ---------- */
        if ((ret == AVERROR_EOF || avio_feof(ic->pb)) && !is->eof) {
            if (is->video_stream >= 0)
                packet_queue_put_nullpacket(&is->videoq, pkt, is->video_stream);
            if (is->audio_stream >= 0)
                packet_queue_put_nullpacket(&is->audioq, pkt, is->audio_stream);
            is->eof = 1;
        }

        if (is->reconnect_attempts > 0 &&
            (ret == AVERROR_EOF || avio_feof(ic->pb) ||
             av_gettime_relative() - is->last_packet_time > READ_STALL_TIMEOUT_US)) {
            /* 断线重连。如果这次连接从头到尾没读到过数据，说明对方虽然接受了连接
             * 但没有送出数据，这一次也算作一次失败的重连，需要消耗重连次数 */
            if (!got_packet && reconnect_left <= 0) {
                store_error(is, "No data received from stream", AVERROR(ETIMEDOUT));
                if (is->callbacks.on_error)
                    is->callbacks.on_error(is->callbacks.opaque, is->error_text);
                notify_state(is, FFPLAY_STATE_ERROR, 0);
                break;
            }
            if (!got_packet)
                reconnect_left--;
            av_log(NULL, AV_LOG_WARNING, "Stream disconnected, reconnecting\n");
            close_input(is);
            connected = 0;
            if (wait_ms(is, is->reconnect_interval_ms) < 0)
                break;
            continue;
        }

        /* 普通的读取错误：等待 10 毫秒后继续，直到超过断线判定时间或者收到关闭请求 */
        if (wait_ms(is, 10) < 0)
            break;
    }

    /* 正常退出：关闭请求（stream_close） */
    if (is->ic)
        close_input(is);
    av_packet_free(&pkt);
    return 0;

give_up:
    if (is->callbacks.on_error)
        is->callbacks.on_error(is->callbacks.opaque, is->error_text);
    notify_state(is, FFPLAY_STATE_ERROR, 0);
    av_packet_free(&pkt);
    return 0;
}


/* ---------------- 对外接口 ---------------- */

/* 进程内只需要初始化一次网络模块 */
static void network_init_fn(void *param)
{
    (void)param;
    avformat_network_init();
}

static void ensure_network_init(void)
{
    ff_call_once(network_init_fn, NULL);
}

/* 解析形如 "key=value,key=value" 的参数串 */
static int parse_options(AVDictionary **dict, const char *str)
{
    while (*str) {
        const char *comma = strchr(str, ',');
        size_t len = comma ? (size_t)(comma - str) : strlen(str);
        char pair[128];
        char *eq;

        if (len == 0 || len >= sizeof(pair))
            return AVERROR(EINVAL);
        memcpy(pair, str, len);
        pair[len] = '\0';

        eq = strchr(pair, '=');
        if (eq)
            *eq++ = '\0';
        av_dict_set(dict, pair, eq ? eq : "", 0);

        str += len;
        if (*str == ',')
            str++;
    }
    return 0;
}

/*
 * 打开一路流并创建播放内核。每次调用都得到一个全新的、与其他实例无关的内核。
 *
 * 这里的工作只有三步：分配实例并初始化队列和时钟、解析传给 libavformat 的参数、
 * 启动读线程。真正耗时的连接过程（建立连接、读取流信息、打开解码器）都在
 * read_thread 里进行，所以本函数会立即返回，不会阻塞界面。
 * 界面上的“刷新”就是先用 ffplay_core_destroy 关闭当前内核，再调用本函数重新连接。
 *
 * 失败时返回 NULL（例如无法分配内存或无法启动读线程）。
 * 连接地址无效这类问题在之后才被发现，通过 callbacks 的 on_error 通知调用方。
 */
FFPlayCore *ffplay_core_create(const char *url, const char *format_options,
                               const FFPlayCoreCallbacks *callbacks)
{
    FFPlayCore *is;

    ensure_network_init();

    is = av_mallocz(sizeof(FFPlayCore));
    if (!is)
        return NULL;
    is->callbacks = *callbacks;
    is->filename = av_strdup(url);
    is->video_stream = is->audio_stream = -1;

    /* 与 ffplay 的默认值一致 */
    is->seek_by_bytes   = -1;
    is->infinite_buffer = -1;
    is->loop            = 0;
    is->reconnect_attempts   = 3;
    is->reconnect_interval_ms = 1000;
    is->av_sync_type    = FFPLAY_SYNC_AUDIO_MASTER;
    is->audio_volume    = AUDIO_VOLUME_MAX;
    is->muted           = 0;

    if (!is->filename)
        goto fail;
    if (format_options && parse_options(&is->format_options, format_options) < 0)
        goto fail;

    /* 建立画面帧队列与音频采样帧队列 */
    if (frame_queue_init(&is->pictq, &is->videoq, VIDEO_PICTURE_QUEUE_SIZE, 1) < 0)
        goto fail;
    if (frame_queue_init(&is->sampq, &is->audioq, SAMPLE_QUEUE_SIZE, 1) < 0)
        goto fail;

    if (packet_queue_init(&is->videoq) < 0 || packet_queue_init(&is->audioq) < 0)
        goto fail;

    is->continue_read_thread = av_mallocz(sizeof(*is->continue_read_thread));
    if (!is->continue_read_thread)
        goto fail;
    ff_cond_init(is->continue_read_thread);

    init_clock(&is->vidclk, &is->videoq.serial);
    init_clock(&is->audclk, &is->audioq.serial);
    init_clock(&is->extclk, &is->extclk.serial);
    ff_mutex_init(&is->speed_lock);
    ff_mutex_init(&is->audio_lock);
    is->playback_speed = 1.0;
    is->audio_speed_last = 1.0;
    is->audio_clock_serial = -1;

    if (ff_thread_create(&is->read_tid, read_thread, is) < 0)
        goto fail;

    return is;

fail:
    stream_close(is);
    return NULL;
}

/*
 * 销毁内核：断开这一路流并等待所有内核线程退出，详见 stream_close。
 * 调用方必须保证在调用之前，已经没有其他线程（例如音频输出设备）在访问这个内核。
 */
void ffplay_core_destroy(FFPlayCore *core)
{
    if (core)
        stream_close(core);
}

void ffplay_core_set_paused(FFPlayCore *core, int paused)
{
    paused = !!paused;
    if (core->paused != paused)
        toggle_pause(core);
}

int ffplay_core_is_paused(const FFPlayCore *core)
{
    return core->paused;
}

void ffplay_core_seek(FFPlayCore *core, int64_t position_us)
{
    stream_seek(core, position_us, 0, 0);
}

void ffplay_core_set_volume(FFPlayCore *core, int volume)
{
    core->audio_volume = AUDIO_VOLUME_MAX * av_clip(volume, 0, 100) / 100;
}

void ffplay_core_set_muted(FFPlayCore *core, int muted)
{
    core->muted = !!muted;
}

int ffplay_core_is_muted(const FFPlayCore *core)
{
    return core->muted;
}

void ffplay_core_set_reconnect(FFPlayCore *core, int max_attempts, int interval_ms)
{
    core->reconnect_attempts = av_clip(max_attempts, 0, INT_MAX);
    core->reconnect_interval_ms = av_clip(interval_ms, 0, INT_MAX);
}

void ffplay_core_set_loop(FFPlayCore *core, int loop)
{
    core->loop = loop;
}

void ffplay_core_set_playback_speed(FFPlayCore *core, double speed)
{
    FFPlayCore *is = core;

    speed = av_clipd(speed, FFPLAY_SPEED_MIN, FFPLAY_SPEED_MAX);
    if (fabs(speed - is->playback_speed) < 1e-6)
        return;

    ff_mutex_lock(&is->speed_lock);
    is->playback_speed = speed;
    ff_mutex_unlock(&is->speed_lock);

    /* 让三个时钟都按新的速度走。set_clock_speed 会先按旧速度折算出当前的时间再切换，
     * 音频为主时钟时，音频实际消耗数据的快慢由 fill_audio 按同一个倍速处理，两边保持一致 */
    set_clock_speed(&is->audclk, speed);
    set_clock_speed(&is->vidclk, speed);
    set_clock_speed(&is->extclk, speed);
}

double ffplay_core_get_playback_speed(FFPlayCore *core)
{
    return get_playback_speed(core);
}

void ffplay_core_set_sync_mode(FFPlayCore *core, int mode)
{
    core->av_sync_type = mode;
}

int64_t ffplay_core_get_duration(FFPlayCore *core)
{
    return core->duration;
}

int64_t ffplay_core_get_position(FFPlayCore *core)
{
    double master = get_master_clock(core);

    return isnan(master) ? -1 : (int64_t)(master * AV_TIME_BASE);
}

int ffplay_core_has_video(const FFPlayCore *core)
{
    return core->video_stream >= 0;
}

int ffplay_core_has_audio(const FFPlayCore *core)
{
    return core->audio_stream >= 0;
}

int ffplay_core_is_realtime(const FFPlayCore *core)
{
    return core->realtime;
}

const AVFrame *ffplay_core_grab_video(FFPlayCore *core, double *remaining_time)
{
    double wait = 0.0;

    return video_refresh(core, remaining_time ? remaining_time : &wait);
}

int ffplay_core_get_audio_buffer_size(FFPlayCore *core)
{
    return core->audio_hw_buf_size;
}

void ffplay_core_audio_pull(FFPlayCore *core, uint8_t *stream, int len)
{
    if (core->audio_tgt.frame_size <= 0) {
        /* 没有打开音频时只输出静音 */
        memset(stream, 0, len);
        return;
    }
    /* 与读线程的重连互斥：重连期间音频相关的数据正在被释放或重建 */
    ff_mutex_lock(&core->audio_lock);
    fill_audio(core, stream, len);
    ff_mutex_unlock(&core->audio_lock);
}

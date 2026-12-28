#include "VideoPlayer.h"

#include "../ffplay_core/ffplay_core.h"
#include "../SpdLogInit/SpdLogInit.hpp"

#include <QAudioFormat>
#include <QAudioOutput>
#include <QDateTime>
#include <QIODevice>
#include <QMetaObject>
#include <QMutex>
#include <QMutexLocker>
#include <QTimer>

#include <atomic>
#include <chrono>
#include <cstring>
#include <string_view>
#include <thread>
#include <vector>

extern "C" {
#include "libavutil/frame.h"
#include "libavutil/log.h"
}

namespace {

/*
 * FFmpeg 的日志回调，代替默认的“打印到控制台”，把日志写进 AVLog 文件。
 * 库内部的各种线程（读线程、解码线程）和界面线程都会调用它，所以只做一件线程安全的事：写日志。
 * 只处理 info 及更高级别的日志，调试级别的过滤在回调里完成。
 */
void avLogCallback(void *item, int level, const char *fmt, va_list args)
{
	// 这个版本的 FFmpeg 把按级别过滤放在默认回调里，换成自定义回调后需要在这里自己过滤
	if (level > av_log_get_level())
		return;

	char line[1024];
	int print_prefix = 1;

	// 按 FFmpeg 默认的格式排版，带“[模块 @ 地址]”前缀，可以通过地址区分是哪一路播放器
	av_log_format_line2(item, level, fmt, args, line, sizeof(line), &print_prefix);

	// 排版结果末尾自带换行，spdlog 还会再加一个，去掉以免日志里出现空行
	size_t length = strlen(line);
	while (length > 0 && (line[length - 1] == '\n' || line[length - 1] == '\r'))
		line[--length] = '\0';

	const spdlog::level::level_enum mapped =
		level <= AV_LOG_ERROR   ? spdlog::level::err   :
		level <= AV_LOG_WARNING ? spdlog::level::warn  :
		level <= AV_LOG_INFO    ? spdlog::level::info  : spdlog::level::debug;

	get_av_logger()->log(mapped, std::string_view(line));
}

// 直播流的解复用参数：RTSP 走 TCP，并限制等待超时，避免断流后一直卡住
constexpr char kLiveFormatOptions[] = "rtsp_transport=tcp,timeout=8000000,max_delay=500000";

// 直播流超过这么久没有新画面就认为卡住了，界面显示“缓冲中”
constexpr qint64 kBufferingDelayMs = 3000;

// 帧引用计数归零后由 QImage 释放这一份引用
void releaseFrame(void *frame)
{
	AVFrame *held = static_cast<AVFrame *>(frame);
	av_frame_free(&held);
}

/*
 * 声音缓冲：音频线程往里写，音频设备往外读。读的一永不等待，有多少给多少。
 *
 * 为什么需要它：Qt 的 Windows 音频插件是在界面线程里向播放器要声音数据的。
 * 如果直接在界面线程里调用 ffplay_core_audio_pull()，断网等情况下内核里“等待声音数据”的
 * 循环就会在界面线程里执行，多路播放器一起等，界面线程就没有时间处理点击和重绘，表现为未响应。
 */
class AudioRingBuffer
{
public:
	explicit AudioRingBuffer(int capacity)
		: m_data(capacity, 0)
	{
	}

	// 写入 len 字节。缓冲已满时放不下的部分丢弃
	void write(const char *source, int len)
	{
		QMutexLocker locker(&m_mutex);
		const int size = int(m_data.size());
		for (int i = 0; i < len && m_count < size; ++i)
		{
			m_data[(m_readIndex + m_count) % size] = source[i];
			++m_count;
		}
	}

	// 读取最多 len 字节，返回实际读到的字节数
	int read(char *target, int len)
	{
		QMutexLocker locker(&m_mutex);
		const int size = int(m_data.size());
		const int copied = qMin(len, m_count);
		for (int i = 0; i < copied; ++i)
		{
			target[i] = m_data[m_readIndex];
			m_readIndex = (m_readIndex + 1) % size;
		}
		m_count -= copied;
		return copied;
	}

	int available() const
	{
		QMutexLocker locker(&m_mutex);
		return m_count;
	}

private:
	mutable QMutex m_mutex;
	std::vector<char> m_data;
	int m_readIndex = 0;
	int m_count = 0;
};

/*
 * 音频线程：相当于 ffplay 里 SDL 的音频回调，只是改由独立的线程来驱动。
 * 周期性地从内核拉取一块声音放进缓冲；没有声音时 ffplay_core_audio_pull 会在内核里等待，
 * 这些等待都发生在本线程里，与界面线程无关。
 */
void audioPullLoop(FFPlayCore *core, AudioRingBuffer *buffer, int bytesPerSecond, const std::atomic<bool> *running)
{
	const int chunk = ffplay_core_get_audio_buffer_size(core);
	const int waitMs = bytesPerSecond > 0 ? qMax(1, chunk * 500 / bytesPerSecond) : 10;

	while (running->load())
	{
		if (chunk <= 0)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
			continue;
		}
		// 缓冲里已经有半个周期以上的声音时先等一等，让缓冲保持少量数据而不是一直被塞满
		if (buffer->available() >= chunk / 2)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(waitMs));
			continue;
		}

		QByteArray data(chunk, 0);
		ffplay_core_audio_pull(core, reinterpret_cast<uint8_t *>(data.data()), chunk);
		buffer->write(data.constData(), chunk);
	}
}

// 音频设备通过它读取声音。注意：Qt 的 Windows 音频插件是在界面线程里调用 readData 的
class AudioInput : public QIODevice
{
public:
	AudioRingBuffer *buffer = nullptr;

protected:
	qint64 readData(char *data, qint64 maxSize) override
	{
		const int size = int(maxSize);
		// 这里在界面线程里执行，绝不能等待：缓冲里有多少给多少，不足的部分补静音
		const int copied = buffer ? buffer->read(data, size) : 0;
		if (copied < size)
			memset(data + copied, 0, size_t(size - copied));
		return maxSize;
	}

	qint64 writeData(const char *, qint64) override { return 0; }
};

QString formatError(const char *message)
{
	return QString::fromUtf8(message);
}

} // namespace

struct VideoPlayer::Impl
{
	VideoPlayer *q = nullptr;
	FFPlayCore *core = nullptr;
	AudioInput *audioInput = nullptr;
	QAudioOutput *audio = nullptr;
	// 音频线程和它写入的声音缓冲，见 audioPullLoop
	AudioRingBuffer *audioBuffer = nullptr;
	std::thread audioThread;
	std::atomic<bool> audioRunning{ false };
	QTimer *refreshTimer = nullptr;

	QString url;
	std::atomic<bool> live{ false };
	std::atomic<int> state{ Stopped };
	std::atomic<qint64> duration{ 0 };
	std::atomic<int> volume{ 80 };
	std::atomic<int> muted{ false };
	std::atomic<double> playbackSpeed{ 1.0 };

	// 每打开一次源自增一次，用来丢弃上一次打开时排队的音频启动请求
	int session = 0;

	// 最新一帧画面，界面通过 takeFrame() 取用
	QImage latestFrame;
	qint64 lastPositionReport = -1;
	qint64 lastFrameMs = 0;
	bool gotFrame = false;
	bool buffering = false;

	// 自动重连配置：只对直播流生效
	int reconnectAttempts = 3;
	int reconnectIntervalMs = 1000;
};

// 以下回调都在内核线程里执行，只做线程安全的转发

int VideoPlayer::coreAudioOpen(void *opaque, int sampleRate, int channels)
{
	Impl *d = static_cast<Impl *>(opaque);
	VideoPlayer *q = d->q;
	const int session = d->session;
	// 音频设备要在界面线程里创建
	QMetaObject::invokeMethod(q, [d, session, sampleRate, channels]
	{
		// 来源已更换或已停止的请求直接丢弃
		if (session == d->session && d->core)
			d->q->startAudio(sampleRate, channels);
	}, Qt::QueuedConnection);
	return 0;
}

// 把内核的状态变化转交给界面
void VideoPlayer::coreState(void *opaque, int state, int attempt)
{
	Impl *d = static_cast<Impl *>(opaque);
	VideoPlayer *q = d->q;
	QMetaObject::invokeMethod(q, [d, state, attempt]
	{
		// 正在连接或重连时还没有画面，界面显示缓冲提示；画面到来后提示自动消失
		if (state == FFPLAY_STATE_CONNECTING || state == FFPLAY_STATE_RECONNECTING)
			d->q->setBuffering(true);
		else if (state == FFPLAY_STATE_ERROR)
			d->q->setBuffering(false);

		emit d->q->coreStateChanged(state, attempt);
		if (state == FFPLAY_STATE_RECONNECTING)
			emit d->q->reconnecting(attempt, d->reconnectAttempts);
	}, Qt::QueuedConnection);
}

void VideoPlayer::coreReady(void *opaque)
{
	Impl *d = static_cast<Impl *>(opaque);
	const qint64 duration = ffplay_core_get_duration(d->core);
	d->duration.store(duration > 0 ? duration / 1000 : 0);

	VideoPlayer *q = d->q;
	QMetaObject::invokeMethod(q, [d] { emit d->q->mediaLoaded(d->duration.load()); }, Qt::QueuedConnection);
}

// 内核已经放弃（重连次数用完或者出现无法恢复的错误）
void VideoPlayer::coreError(void *opaque, const char *message)
{
	Impl *d = static_cast<Impl *>(opaque);
	const QString text = formatError(message);
	VideoPlayer *q = d->q;
	QMetaObject::invokeMethod(q, [d, text]
	{
		d->q->setBuffering(false);
		d->q->setState(Stopped);
		emit d->q->errorOccurred(text);
	}, Qt::QueuedConnection);
}

void VideoPlayer::installLogHandler()
{
	// 只记录 info 及更重要的日志。调试级别的日志每个数据包都有好几条，
	// 会让 AVLog 很快被刷满，也会拖慢读取和解码线程
	av_log_set_level(AV_LOG_INFO);
	av_log_set_callback(avLogCallback);
}

VideoPlayer::VideoPlayer(QObject *parent)
	: QObject(parent)
	, d(std::make_unique<Impl>())
{
	d->q = this;
	d->refreshTimer = new QTimer(this);
	d->refreshTimer->setInterval(FFPLAY_REFRESH_INTERVAL_MS);
	connect(d->refreshTimer, &QTimer::timeout, this, &VideoPlayer::tick);
}

VideoPlayer::~VideoPlayer()
{
	stop();
	delete d->refreshTimer;
}

/*
 * 打开源并立即开始播放。
 *
 * 第一步就是 stop()：如果当前已经有流在播放，先把它完整断开（见 stop() 里的说明），
 * 所以这个函数同时承担了“首次打开”和“刷新时重连”两种场景。
 *
 * 随后新建内核。建立连接、读取流信息等工作都在内核的读线程里进行，
 * 这个函数本身会立刻返回，不会让界面卡住。在内核送出第一帧画面之前，
 * 播放器保持“缓冲中”状态，界面据此显示缓冲提示。
 */
void VideoPlayer::open(const QString &url, bool live)
{
	// 断开当前正在播放的流（如果有的话）
	stop();

	d->url = url;
	d->live.store(live);
	d->duration.store(0);
	d->playbackSpeed.store(1.0);
	// 清空上一路流的画面和播放位置，重新开始计时
	d->latestFrame = QImage();
	d->lastPositionReport = -1;
	d->lastFrameMs = QDateTime::currentMSecsSinceEpoch();
	d->gotFrame = false;
	setBuffering(true);
	++d->session;

	// 新建内核，开始重新连接
	const QByteArray source = url.toUtf8();
	const FFPlayCoreCallbacks callbacks = { d.get(), coreAudioOpen, coreState, coreReady, nullptr, coreError };
	d->core = ffplay_core_create(source.constData(), live ? kLiveFormatOptions : nullptr, &callbacks);
	if (!d->core)
	{
		setBuffering(false);
		emit errorOccurred(QStringLiteral("无法打开视频源：%1").arg(url));
		return;
	}

	// 只有直播流自动重连；本地文件播放失败不需要重连
	ffplay_core_set_reconnect(d->core, live ? d->reconnectAttempts : 0, d->reconnectIntervalMs);

	ffplay_core_set_volume(d->core, d->volume.load());
	ffplay_core_set_muted(d->core, d->muted.load());
	ffplay_core_set_playback_speed(d->core, d->playbackSpeed.load());

	setState(Playing);
	d->refreshTimer->start();
}

/*
 * 画面上的“刷新”。
 *
 * 刷新的做法是：把当前这一路流彻底断开，再按原来的地址重新连接一次。
 * 它不是“丢弃旧画面、直接取最新一帧”那种轻量操作，区别如下：
 *
 *   1. 断开：stop() 会关闭音频设备，并销毁整个播放内核（ffplay_core_destroy）。
 *      内核销毁时会依次做这些事：
 *        - 通知读线程退出，并等待它结束。读线程如果正卡在网络读取
 *          （例如 RTSP 取包）上，会通过中断回调及时退出；
 *        - 中止音频、视频的包队列和帧队列，等待两个解码线程退出；
 *        - 关闭与摄像头或流媒体服务器的连接（avformat_close_input），
 *          对 RTSP 来说这一步会向对方发送 TEARDOWN 请求；
 *        - 释放所有缓冲的数据包、解码后的帧、解码器。
 *   2. 重连：ffplay_core_create 新建一个内核，重新经历
 *      “建立连接 -> 读取流信息 -> 打开解码器 -> 等待第一帧”的完整过程。
 *
 * 采用这种方式的原因：刷新主要用来处理画面卡死、花屏、连接异常等情况，
 * 这些问题往往出在连接或解码器内部，只丢弃旧帧无法恢复；
 * 全部推倒重来虽然要等一小段时间（期间界面显示“缓冲中”），但状态一定干净。
 *
 * 断开到第一帧出来之间的这段时间，播放器处于“缓冲中”状态（见 open() 和 tick()）。
 * 如果连接失败，会发出 errorOccurred，播放器回到停止状态。
 */
void VideoPlayer::reload()
{
	const QString url = d->url;
	if (!url.isEmpty())
		open(url, d->live.load());
}

bool VideoPlayer::isBuffering() const
{
	return d->buffering;
}

void VideoPlayer::setPlaybackSpeed(double speed)
{
	d->playbackSpeed.store(speed);
	if (d->core)
		ffplay_core_set_playback_speed(d->core, speed);
}

double VideoPlayer::playbackSpeed() const
{
	return d->playbackSpeed.load();
}

void VideoPlayer::setReconnect(int attempts, int intervalMs)
{
	d->reconnectAttempts = qMax(0, attempts);
	d->reconnectIntervalMs = qMax(0, intervalMs);
	if (d->core && d->live.load())
		ffplay_core_set_reconnect(d->core, d->reconnectAttempts, d->reconnectIntervalMs);
}

void VideoPlayer::play()
{
	if (d->state.load() != Paused)
		return;

	if (d->core)
		ffplay_core_set_paused(d->core, 0);
	setState(Playing);
	applyAudioState();
}

void VideoPlayer::pause()
{
	if (d->state.load() != Playing)
		return;

	if (d->core)
		ffplay_core_set_paused(d->core, 1);
	setState(Paused);
	applyAudioState();
}

void VideoPlayer::togglePlay()
{
	if (d->state.load() == Playing)
		pause();
	else if (d->state.load() == Paused)
		play();
}

/*
 * 停止播放，并把这一路流彻底断开。
 *
 * 顺序不能随意调换：
 *   1. 先停掉画面刷新定时器，保证之后的操作期间界面线程不会再访问内核；
 *   2. 关闭音频（见 releaseAudio）：先结束音频线程，再关闭音频设备。
 *      音频线程会调用内核拉取声音数据，并且在内核里可能有短暂的等待，
 *      必须等它完全退出之后内核才能被销毁，否则它可能访问已经释放的内存；
 *   3. 销毁内核：中断网络读取、退出读线程和解码线程、断开与对方的连接、
 *      释放缓冲数据。ffplay_core_destroy 会一直等到所有内核线程都退出才返回。
 *
 * 这个函数在三种情况下被调用：界面上停止、打开新的地址之前、刷新时重连之前。
 */
void VideoPlayer::stop()
{
	d->refreshTimer->stop();
	releaseAudio();
	if (d->core)
	{
			// 音频线程和音频设备此时都已经关闭，可以安全地销毁内核
		ffplay_core_destroy(d->core);
		d->core = nullptr;
	}
	d->latestFrame = QImage();
	setBuffering(false);
	setState(Stopped);
}

void VideoPlayer::seek(qint64 ms)
{
	if (d->state.load() == Stopped || d->live.load() || !d->core)
		return;

	ffplay_core_seek(d->core, qMax<qint64>(ms, 0) * 1000);
}

void VideoPlayer::setVolume(int volume)
{
	d->volume.store(qBound(0, volume, 100));
	if (d->core)
		ffplay_core_set_volume(d->core, d->volume.load());
}

void VideoPlayer::setMuted(bool muted)
{
	d->muted.store(muted);
	if (d->core)
		ffplay_core_set_muted(d->core, d->muted.load());
}

VideoPlayer::State VideoPlayer::state() const { return State(d->state.load()); }
bool VideoPlayer::isLive() const { return d->live.load(); }
qint64 VideoPlayer::durationMs() const { return d->duration.load(); }
int VideoPlayer::volume() const { return d->volume.load(); }
bool VideoPlayer::isMuted() const { return d->muted.load(); }
const QString &VideoPlayer::source() const { return d->url; }

bool VideoPlayer::takeFrame(QImage &frame)
{
	frame = d->latestFrame;
	return !frame.isNull();
}

/*
 * 打开音频设备并启动音频线程。由内核在确定音频参数之后，通过回调在界面线程里调用。
 *
 * 声音数据的流向：
 *   音频解码线程（内核内部） -> sampq 队列（内核内部）
 *     -> 音频线程 audioPullLoop（本文件，可以等待） -> AudioRingBuffer
 *     -> 音频设备（它在界面线程里通过 AudioInput::readData 取数据，不可以等待）
 *
 * 注意：这里由界面线程执行，所以只做“创建对象、启动线程和设备”这些立刻能完成的操作，
 * 任何可能等待的事情都不能放在这里。
 */
void VideoPlayer::startAudio(int sampleRate, int channelCount)
{
	releaseAudio();

	QAudioFormat format;
	format.setSampleRate(sampleRate);
	format.setChannelCount(channelCount);
	// Qt 5 的写法：16 位有符号整型 PCM
	format.setCodec("audio/pcm");
	format.setSampleSize(16);
	format.setSampleType(QAudioFormat::SignedInt);

	QAudioOutput *output = new QAudioOutput(format, this);
	// 设备内部按两个周期保留数据，与内核估算音频延迟时的假设一致
	output->setBufferSize(2 * ffplay_core_get_audio_buffer_size(d->core));

	AudioInput *input = new AudioInput;

	// 声音由独立的音频线程从内核拉取后放进缓冲，音频设备（在界面线程里）只从缓冲读取
	const int chunkBytes = ffplay_core_get_audio_buffer_size(d->core);
	const int bytesPerSecond = sampleRate * channelCount * 2;   // 16 位采样，每个采样 2 字节
	d->audioBuffer = new AudioRingBuffer(chunkBytes * 2);
	d->audioRunning.store(true);
	d->audioThread = std::thread(audioPullLoop, d->core, d->audioBuffer, bytesPerSecond, &d->audioRunning);
	input->buffer = d->audioBuffer;

	input->open(QIODevice::ReadOnly | QIODevice::Unbuffered);
	output->start(input);

	d->audioInput = input;
	d->audio = output;
	applyAudioState();
}

void VideoPlayer::applyAudioState()
{
	if (QAudioOutput *output = d->audio)
	{
		// 音量由内核处理，这里保持设备音量不变
		output->setVolume(1.0f);

		if (d->state.load() == Playing)
			output->resume();
		else if (d->state.load() == Paused)
			output->suspend();
	}
}

void VideoPlayer::releaseAudio()
{
	// 先结束音频线程：它可能正在内核里等待声音数据，必须等它退出之后内核才能被销毁
	if (d->audioThread.joinable())
	{
		d->audioRunning.store(false);
		d->audioThread.join();
	}
	if (d->audio)
	{
		d->audio->stop();
		delete d->audio;
		d->audio = nullptr;
	}
	if (d->audioInput)
	{
		delete d->audioInput;
		d->audioInput = nullptr;
	}
	if (d->audioBuffer)
	{
		delete d->audioBuffer;
		d->audioBuffer = nullptr;
	}
}

void VideoPlayer::setState(State state)
{
	if (d->state.exchange(state) == state)
		return;
	emit stateChanged(int(state));
}

void VideoPlayer::setBuffering(bool buffering)
{
	if (d->buffering == buffering)
		return;
	d->buffering = buffering;
	emit bufferingChanged(buffering);
}

void VideoPlayer::tick()
{
	FFPlayCore *core = d->core;
	if (!core)
		return;

	const qint64 now = QDateTime::currentMSecsSinceEpoch();

	// 内核只在画面变化时返回帧；增加一份引用后交给 QImage 保管，画面数据不做拷贝
	if (const AVFrame *frame = ffplay_core_grab_video(core, nullptr))
	{
		AVFrame *held = av_frame_alloc();
		if (held && av_frame_ref(held, frame) == 0)
		{
			d->lastFrameMs = now;
			d->gotFrame = true;
			setBuffering(false);
			d->latestFrame = QImage(held->data[0], held->width, held->height, held->linesize[0],
				QImage::Format_RGB32, releaseFrame, held);
			emit frameAvailable();
		}
		else
			av_frame_free(&held);
	}

	// 两种情况显示“缓冲中”：打开或重连之后还没有等到第一帧；直播流长时间没有新画面
	setBuffering(!d->gotFrame || (d->live.load() && d->state.load() == Playing && now - d->lastFrameMs >= kBufferingDelayMs));

	// 播放位置每 100 毫秒向界面报告一次
	const qint64 position = ffplay_core_get_position(core);
	if (position >= 0 && position / 100000 != d->lastPositionReport)
	{
		d->lastPositionReport = position / 100000;
		emit positionChanged(position / 1000);
	}
}

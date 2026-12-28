#pragma once

#include <QImage>
#include <QObject>

#include <memory>

struct AVPacket;
struct AVStream;
class AVCodecContext;

/**
 * 单路视频播放器：播放内核由 ffplay 移植而来（见 ffplay_core），负责解复用、解码、音视频同步和跳转。
 * 画面通过 frameAvailable() 通知界面取帧，声音交给 Qt 音频设备从内核拉取数据。
 * 除析构外的方法都只在界面线程里调用。
 */
class VideoPlayer : public QObject
{
	Q_OBJECT

public:
	enum State { Stopped, Playing, Paused };
	Q_ENUM(State)

	explicit VideoPlayer(QObject *parent = nullptr);
	~VideoPlayer() override;

	// 把 FFmpeg 内部的日志转到 AVLog 文件。必须在 init_av_logger() 之后调用，整个程序调用一次。
	static void installLogHandler();

	// 打开源并立即开始播放。live 为 true 表示直播流（不显示进度）。
	void open(const QString &url, bool live);
	// 重新打开当前的源（直播画面上的“刷新”）
	void reload();
	void play();
	void pause();
	void togglePlay();
	void stop();

	// 设置直播流的自动重连：连不上或者中途断线时最多重连 attempts 次，每次间隔 intervalMs 毫秒。
	// attempts 为 0 表示不自动重连。默认 3 次、1000 毫秒。
	void setReconnect(int attempts, int intervalMs);

	// 播放倍速（只对录像和本地文件有意义）：1.0 为正常速度，2.0 为两倍速，0.5 为半速，声音音调不变。
	// 每次打开新的源都会恢复为 1.0。
	void setPlaybackSpeed(double speed);

	void seek(qint64 ms);
	void setVolume(int volume);
	void setMuted(bool muted);

	State state() const;
	bool isLive() const;
	// 是否正在等待画面：刚打开、刷新之后，或者直播流卡住时为 true
	bool isBuffering() const;
	qint64 durationMs() const;
	int volume() const;
	bool isMuted() const;
	double playbackSpeed() const;
	const QString &source() const;

	// 取走最新的一帧（界面线程调用）。有画面时返回 true。
	bool takeFrame(QImage &frame);

signals:
	void frameAvailable();
	void stateChanged(int state);
	void mediaLoaded(qint64 durationMs);
	void positionChanged(qint64 ms);
	void errorOccurred(const QString &message);
	void audioFormatReady(int sampleRate, int channelCount);
	void bufferingChanged(bool buffering);
	// 内核状态发生变化：state 取值为 FFPLAY_STATE_xxx，重连时 attempt 为第几次重连（从 1 开始）
	void coreStateChanged(int state, int attempt);
	// 直播流正在重连：第 attempt 次，总共 attempts 次
	void reconnecting(int attempt, int attempts);

private slots:
	void startAudio(int sampleRate, int channelCount);

private:
	// 每个画面格刷新周期调用一次：从内核取画面和播放位置
	void tick();

	// 以下四个是传给内核的回调，在内核线程里执行
	static int coreAudioOpen(void *opaque, int sampleRate, int channels);
	static void coreState(void *opaque, int state, int attempt);
	static void coreReady(void *opaque);
	static void coreError(void *opaque, const char *message);

	void setState(State state);
	void setBuffering(bool buffering);
	void applyAudioState();
	void releaseAudio();

	struct Impl;
	std::unique_ptr<Impl> d;
};

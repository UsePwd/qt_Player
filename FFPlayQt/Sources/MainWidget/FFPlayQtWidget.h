#pragma once

#include <QString>
#include <QWidget>
#include <array>


class QButtonGroup;
class QComboBox;
class QGridLayout;
class QLabel;
class QListWidget;
class QPushButton;
class RecordingTimeline;
class QSlider;
class QStackedWidget;
class QToolButton;
class TitleBar;
class VideoPlayer;
class VideoView;

/**
 * 主界面：左侧是"实时直播 / 录像回放"两个页面的源列表。
 * 右侧跟随左侧页面切换：
 * - 实时直播：可切换 1/4/9 分屏的视频墙，每格绑定一个独立的播放器；
 * - 录像回放：一个单独的大画面和它自己的播放控制条（播放/暂停、进度条、音量），
 *   使用独立的播放器，不占用视频墙的画面格。
 */
class FFPlayQtWidget : public QWidget
{
	Q_OBJECT

public:
	explicit FFPlayQtWidget(QWidget *parent = nullptr);
	~FFPlayQtWidget() override;

	// 把本地视频文件加入"录像回放"列表，并切换到录像回放页面播放
	void openFile(const QString &path);

protected:
	void showEvent(QShowEvent *event) override;
	void changeEvent(QEvent *event) override;
	void keyPressEvent(QKeyEvent *event) override;
	void closeEvent(QCloseEvent *event) override;

private:
	void buildUi();
	QWidget *buildLivePage();
	// 左侧录像回放页：录像文件列表
	QWidget *buildPlaybackListPage();
	QWidget *buildLiveWall();
	// 右侧录像回放页：单个大画面 + 播放控制条
	QWidget *buildPlaybackPage();
	QWidget *buildToolbar();
	void applyStyle();
	void enableNativeResize();

	QWidget *createSplitButton(int count);
	void setSplit(int count);
	void setSelected(int index);
	void rebuildGrid();
	void updateSelection();

	VideoPlayer *selectedPlayer() const;
	void syncViewTitles();
	// 直播源：播放到视频墙里当前选中的画面
	void playSource(const QString &url, const QString &name, bool live);
	// 录像文件：在录像回放页面的大画面里播放
	void playFile(const QString &path);
	void stopAll();
	void toggleFullscreen();
	void enlargeSelectedView();
	// 空格键：直播页暂停/恢复选中的画面，录像回放页暂停/恢复正在播放的录像
	void toggleCurrentPlayback();

	void addLiveSource();
	void openLocalFiles();
	void openRecordDirectory();
	void addFilesToList(const QStringList &files);
	void playSelectedListItem();
	void removeSelectedListItem(QListWidget *list);

	void updateTransport();
	void updateTransportEnabled();
	void setPlaybackInfo(const QString &text);

	std::array<VideoPlayer *, 9> m_players{};
	std::array<VideoView *, 9> m_views{};
	std::array<QString, 9> m_titles{};
	// 文件播放进度（毫秒），用于进度条显示
	std::array<qint64, 9> m_positions{};
	// 第 i 个画面当前显示的是哪个播放器
	std::array<int, 9> m_playerOfView{};

	// 录像回放页面自己的播放器和画面，与视频墙互不相干
	VideoPlayer *m_playbackPlayer = nullptr;
	VideoView *m_playbackView = nullptr;
	qint64 m_playbackPosition = 0;

	TitleBar *m_titleBar = nullptr;
	// 左侧页面和右侧页面按同一个下标切换：0 实时直播，1 录像回放
	QStackedWidget *m_pages = nullptr;
	QStackedWidget *m_rightPages = nullptr;
	QGridLayout *m_grid = nullptr;
	QListWidget *m_liveList = nullptr;
	QListWidget *m_fileList = nullptr;
	RecordingTimeline *m_progress = nullptr;
	QSlider *m_volume = nullptr;
	QLabel *m_timeLabel = nullptr;
	QLabel *m_statusLabel = nullptr;
	QPushButton *m_playButton = nullptr;
	QPushButton *m_muteButton = nullptr;
	// 录像回放的倍速下拉框
	QComboBox *m_speedBox = nullptr;
	QButtonGroup *m_splitGroup = nullptr;
	QPushButton *m_fullscreenButton = nullptr;

	int m_split = 4;
	int m_splitBeforeEnlarge = 4;
	int m_selected = 0;
	// 双击放大时记下画面原来的位置，再次双击后放回去
	int m_enlargedFrom = -1;
	bool m_nativeResizeEnabled = false;
};

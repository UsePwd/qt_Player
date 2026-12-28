#include "FFPlayQtWidget.h"

#include "TitleBar.h"
#include "RecordingTimeline.h"
#include "../Player/VideoPlayer.h"
#include "../Player/VideoView.h"

#include <QApplication>
#include <QButtonGroup>
#include <QCloseEvent>
#include <QComboBox>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QPushButton>
#include <QScreen>
#include <QSlider>
#include <QStackedWidget>
#include <QVBoxLayout>

#include <climits>
#include <utility>

#ifdef Q_OS_WIN
#include <windows.h>
#endif

namespace {

constexpr int kSidePanelWidth = 296;
constexpr int kLivePageIndex = 0;
constexpr int kPlaybackPageIndex = 1;

QString formatTime(qint64 ms)
{
	const qint64 total = qMax<qint64>(ms, 0) / 1000;
	const qint64 hours = total / 3600;
	const qint64 minutes = (total % 3600) / 60;
	const qint64 seconds = total % 60;
	if (hours > 0)
		return QStringLiteral("%1:%2:%3").arg(hours).arg(minutes, 2, 10, QChar('0')).arg(seconds, 2, 10, QChar('0'));
	return QStringLiteral("%1:%2").arg(minutes, 2, 10, QChar('0')).arg(seconds, 2, 10, QChar('0'));
}

QLabel *makeSectionLabel(const QString &text, QWidget *parent)
{
	QLabel *label = new QLabel(text, parent);
	label->setObjectName(QStringLiteral("SectionTitle"));
	return label;
}

QPushButton *makePushButton(const QString &text, QWidget *parent)
{
	QPushButton *button = new QPushButton(text, parent);
	button->setCursor(Qt::PointingHandCursor);
	return button;
}

} // namespace

FFPlayQtWidget::FFPlayQtWidget(QWidget *parent)
	: QWidget(parent)
{
	setObjectName(QStringLiteral("AppRoot"));
	setWindowFlags(Qt::Window | Qt::FramelessWindowHint | Qt::WindowSystemMenuHint | Qt::WindowMinMaxButtonsHint);
	setWindowTitle(QStringLiteral("FFPlayQt 视频监控"));
	setMinimumSize(1000, 640);
	resize(1280, 800);

	buildUi();
	applyStyle();
	setSplit(m_split);
	setSelected(0);
}

FFPlayQtWidget::~FFPlayQtWidget()
{
	stopAll();
}


void FFPlayQtWidget::buildUi()
{
	m_titleBar = new TitleBar(this);
	m_titleBar->setWindowTitleText(windowTitle());
	connect(m_titleBar, &TitleBar::minimizeRequested, this, &QWidget::showMinimized);
	connect(m_titleBar, &TitleBar::maximizeRequested, this, [this]
	{
		if (isFullScreen() || isMaximized())
			showNormal();
		else
			showMaximized();
	});
	connect(m_titleBar, &TitleBar::closeRequested, this, &QWidget::close);

	// 左侧：源列表面板
	QWidget *sidePanel = new QWidget(this);
	sidePanel->setObjectName(QStringLiteral("SidePanel"));
	sidePanel->setFixedWidth(kSidePanelWidth);

	QPushButton *liveTab = makePushButton(QStringLiteral("实时直播"), sidePanel);
	QPushButton *playbackTab = makePushButton(QStringLiteral("录像回放"), sidePanel);
	liveTab->setObjectName(QStringLiteral("TabBtn"));
	playbackTab->setObjectName(QStringLiteral("TabBtn"));
	liveTab->setCheckable(true);
	playbackTab->setCheckable(true);
	liveTab->setChecked(true);

	QButtonGroup *tabGroup = new QButtonGroup(this);
	tabGroup->setExclusive(true);
	tabGroup->addButton(liveTab, kLivePageIndex);
	tabGroup->addButton(playbackTab, kPlaybackPageIndex);
	// 左侧的列表和右侧的画面一起切换
	connect(tabGroup, QOverload<int>::of(&QButtonGroup::buttonClicked), this, [this](int index)
	{
		m_pages->setCurrentIndex(index);
		m_rightPages->setCurrentIndex(index);
	});

	m_pages = new QStackedWidget(sidePanel);
	m_pages->addWidget(buildLivePage());
	m_pages->addWidget(buildPlaybackListPage());

	QHBoxLayout *tabRow = new QHBoxLayout;
	tabRow->setContentsMargins(0, 0, 0, 0);
	tabRow->setSpacing(6);
	tabRow->addWidget(liveTab);
	tabRow->addWidget(playbackTab);

	QVBoxLayout *sideLayout = new QVBoxLayout(sidePanel);
	sideLayout->setContentsMargins(12, 12, 12, 12);
	sideLayout->setSpacing(10);
	sideLayout->addLayout(tabRow);
	sideLayout->addWidget(m_pages, 1);

	// 右侧：直播页（工具栏 + 视频墙）和录像回放页（大画面 + 播放控制条），下面是公共的状态栏
	QWidget *column = new QWidget(this);
	m_rightPages = new QStackedWidget(column);
	m_rightPages->addWidget(buildLiveWall());
	m_rightPages->addWidget(buildPlaybackPage());

	m_statusLabel = new QLabel(column);
	m_statusLabel->setObjectName(QStringLiteral("StatusText"));
	setPlaybackInfo(QStringLiteral("双击画面 放大/还原　|　F 全屏　|　Esc 退出全屏　|　空格 播放/暂停"));

	QWidget *statusBar = new QWidget(column);
	statusBar->setObjectName(QStringLiteral("StatusBar"));
	statusBar->setFixedHeight(28);
	QHBoxLayout *statusLayout = new QHBoxLayout(statusBar);
	statusLayout->setContentsMargins(12, 0, 12, 0);
	statusLayout->addWidget(m_statusLabel);
	statusLayout->addStretch();

	QVBoxLayout *columnLayout = new QVBoxLayout(column);
	columnLayout->setContentsMargins(0, 0, 0, 0);
	columnLayout->setSpacing(0);
	columnLayout->addWidget(m_rightPages, 1);
	columnLayout->addWidget(statusBar);

	QHBoxLayout *body = new QHBoxLayout;
	body->setContentsMargins(0, 0, 0, 0);
	body->setSpacing(0);
	body->addWidget(sidePanel);
	body->addWidget(column, 1);

	QVBoxLayout *root = new QVBoxLayout(this);
	root->setContentsMargins(1, 1, 1, 1);
	root->setSpacing(0);
	root->addWidget(m_titleBar);
	root->addLayout(body, 1);
}

QWidget *FFPlayQtWidget::buildToolbar()
{
	QWidget *toolbar = new QWidget(this);
	toolbar->setObjectName(QStringLiteral("Toolbar"));
	toolbar->setFixedHeight(46);

	m_splitGroup = new QButtonGroup(toolbar);
	m_splitGroup->setExclusive(true);

	QLabel *splitLabel = makeSectionLabel(QStringLiteral("分屏"), toolbar);
	QWidget *splitBox = new QWidget(toolbar);
	QHBoxLayout *splitLayout = new QHBoxLayout(splitBox);
	splitLayout->setContentsMargins(0, 0, 0, 0);
	splitLayout->setSpacing(4);
	for (int count : { 1, 4, 9 })
	{
		QPushButton *button = makePushButton(QString::number(count), splitBox);
		button->setObjectName(QStringLiteral("SplitBtn"));
		button->setCheckable(true);
		button->setToolTip(QStringLiteral("%1 分屏").arg(count));
		m_splitGroup->addButton(button, count);
		splitLayout->addWidget(button);
	}
	connect(m_splitGroup, QOverload<int>::of(&QButtonGroup::buttonClicked), this, [this](int count)
	{
		m_enlargedFrom = -1;
		setSplit(count);
	});

	QPushButton *stopAllButton = makePushButton(QStringLiteral("停止全部"), toolbar);
	connect(stopAllButton, &QPushButton::clicked, this, &FFPlayQtWidget::stopAll);

	m_fullscreenButton = makePushButton(QStringLiteral("全屏"), toolbar);
	connect(m_fullscreenButton, &QPushButton::clicked, this, &FFPlayQtWidget::toggleFullscreen);

	QHBoxLayout *layout = new QHBoxLayout(toolbar);
	layout->setContentsMargins(12, 0, 12, 0);
	layout->setSpacing(6);
	layout->addWidget(splitLabel);
	layout->addWidget(splitBox);
	layout->addStretch();
	layout->addWidget(stopAllButton);
	layout->addWidget(m_fullscreenButton);
	return toolbar;
}

QWidget *FFPlayQtWidget::buildLiveWall()
{
	QWidget *page = new QWidget;
	page->setObjectName(QStringLiteral("LiveWall"));

	QWidget *gridHost = new QWidget(page);
	m_grid = new QGridLayout(gridHost);
	m_grid->setContentsMargins(6, 6, 6, 6);
	m_grid->setSpacing(6);

	for (int i = 0; i < 9; ++i)
	{
		m_players[i] = new VideoPlayer(this);
		m_views[i] = new VideoView(gridHost);
		m_playerOfView[i] = i;

		const int index = i;
		// 播放器的通知只刷新当前绑定着它的画面
		const auto refreshBoundViews = [this, index]
		{
			for (VideoView *view : m_views)
			{
				if (view->player() == m_players[index])
					view->refresh();
			}
		};
		connect(m_players[i], &VideoPlayer::frameAvailable, this, refreshBoundViews);
		connect(m_players[i], &VideoPlayer::stateChanged, this, refreshBoundViews);
		connect(m_players[i], &VideoPlayer::positionChanged, this, [this, index](qint64 ms) { m_positions[index] = ms; });
		connect(m_players[i], &VideoPlayer::errorOccurred, this, [this, index](const QString &message)
		{
			setPlaybackInfo(QStringLiteral("画面 %1 播放失败：%2").arg(index + 1).arg(message));
		});

		connect(m_views[i], &VideoView::clicked, this, [this, index] { setSelected(index); });
		connect(m_views[i], &VideoView::closeRequested, this, [this, index]
		{
			// 只关闭这个画面当前播放的流，画面格本身保留
			m_titles[m_playerOfView[index]].clear();
			m_players[m_playerOfView[index]]->stop();
			syncViewTitles();
			setPlaybackInfo(QStringLiteral("已关闭画面 %1").arg(index + 1));
		});
		connect(m_views[i], &VideoView::doubleClicked, this, [this, index]
		{
			setSelected(index);
			enlargeSelectedView();
		});
	}
	m_views[0]->setHint(QStringLiteral("请在左侧选择视频源"));
	syncViewTitles();

	QVBoxLayout *layout = new QVBoxLayout(page);
	layout->setContentsMargins(0, 0, 0, 0);
	layout->setSpacing(0);
	layout->addWidget(buildToolbar());
	layout->addWidget(gridHost, 1);
	return page;
}


namespace {

const char *const kAppStyle = R"(
* {
    font-family: "Microsoft YaHei UI", "Microsoft YaHei", "Segoe UI";
    font-size: 13px;
    color: #d7dee8;
}
QWidget#AppRoot { background: #0f141b; }
QWidget#TitleBar { background: #161d27; }
QLabel#AppName { font-size: 15px; font-weight: 600; color: #eef2f7; }
QPushButton#WinBtn {
    background: transparent; border: none; border-radius: 0;
    padding: 0; margin: 0; font-size: 13px; color: #aab6c5;
}
QPushButton#WinBtn:hover { background: #2b3646; color: #ffffff; }
QPushButton#CloseBtn:hover { background: #e81123; color: #ffffff; }

QWidget#SidePanel { background: #161d27; border-right: 1px solid #232c38; }
QWidget#Toolbar { background: #161d27; border-bottom: 1px solid #232c38; }
QWidget#StatusBar { background: #161d27; border-top: 1px solid #232c38; }
QWidget#LiveWall { background: #0f141b; }
/* 录像回放页：黑色画面 + 画面下方的播放控制条 */
QWidget#PlaybackPage { background: #000000; }
QWidget#PlaybackControls { background: #161d27; border-top: 1px solid #232c38; }
QPushButton#TransportBtn { background: #0e7490; border: 1px solid #22d3ee; border-radius: 16px; color: #ffffff; font-weight: 600; }
QPushButton#TransportBtn:hover { background: #155e75; }
QPushButton#TransportBtn:pressed { background: #164e63; }
QPushButton#TransportBtn:checked { background: #22d3ee; border-color: #67e8f9; color: #082f49; }
QPushButton#TransportBtn:disabled { background: #1a2029; border-color: #232c38; color: #5c6878; font-weight: 400; }
/* 录像回放控制条上的倍速下拉框 */
QComboBox {
    background: #222b38; border: 1px solid #2d3846; border-radius: 6px;
    padding: 4px 24px 4px 10px; min-width: 56px;
}
QComboBox:hover { background: #2b3646; border-color: #3b4a5e; }
QComboBox::drop-down { border: none; width: 22px; }
QComboBox::down-arrow {
    width: 0; height: 0; margin-top: 1px;
    border-left: 4px solid transparent; border-right: 4px solid transparent; border-top: 5px solid #8b98a9;
}
QComboBox QAbstractItemView {
    background: #161d27; border: 1px solid #2d3846; padding: 4px; outline: 0;
    selection-background-color: #1f3a4a; selection-color: #67e8f9;
}
QLabel#StatusText { color: #7f8ca0; font-size: 12px; }
QLabel#SectionTitle { color: #8b98a9; font-size: 12px; }

QPushButton {
    background: #222b38; border: 1px solid #2d3846; border-radius: 6px;
    padding: 5px 12px;
}
QPushButton:hover { background: #2b3646; border-color: #3b4a5e; }
QPushButton:pressed { background: #1b222d; }
QPushButton:disabled { color: #5c6878; background: #1a2029; border-color: #232c38; }
QPushButton:checked { background: #0e7490; border-color: #22d3ee; color: #ffffff; }
/* 画面格右上角的刷新、暂停按钮：半透明，叠在视频画面上 */
QPushButton#cellButton {
    background: rgba(8, 12, 18, 170); border: 1px solid rgba(148, 163, 184, 90); border-radius: 12px;
    padding: 0; color: #e2e8f0; font-size: 12px;
}
QPushButton#cellButton:hover { background: rgba(15, 23, 42, 220); border-color: #22d3ee; color: #ffffff; }
QPushButton#TabBtn { padding: 7px 0; }
QPushButton#SplitBtn { min-width: 36px; padding: 5px 0; }

QListWidget {
    background: #0f141b; border: 1px solid #232c38; border-radius: 6px;
    padding: 4px; outline: 0;
}
QListWidget::item { padding: 7px 6px; border-radius: 4px; color: #c3cdda; }
QListWidget::item:hover { background: #1b2431; }
QListWidget::item:selected { background: #1f3a4a; color: #67e8f9; }

QSlider::groove:horizontal { height: 4px; background: #2a3442; border-radius: 2px; }
QSlider::sub-page:horizontal { background: #22d3ee; border-radius: 2px; }
QSlider::handle:horizontal {
    width: 12px; height: 12px; margin: -4px 0; border-radius: 6px;
    background: #e6f6fb;
}
QSlider::handle:horizontal:hover { background: #ffffff; }
QSlider::handle:horizontal:disabled { background: #5c6878; }
QLabel#TimeText { color: #9fb0c3; font-size: 12px; }
/* 录像回放控制条上的时间：等宽数字，避免每 100 毫秒刷新时左右跳动 */
QLabel#TimeText { font-family: "Consolas", "Microsoft YaHei UI"; font-size: 14px; color: #d7dee8; }
)";

} // namespace

QWidget *FFPlayQtWidget::buildLivePage()
{
	QWidget *page = new QWidget;

	QPushButton *addButton = makePushButton(QStringLiteral("添加直播源"), page);
	connect(addButton, &QPushButton::clicked, this, &FFPlayQtWidget::addLiveSource);

	QLabel *title = makeSectionLabel(QStringLiteral("直播源列表"), page);
	QHBoxLayout *header = new QHBoxLayout;
	header->setContentsMargins(0, 0, 0, 0);
	header->addWidget(title);
	header->addStretch();
	header->addWidget(addButton);

	m_liveList = new QListWidget(page);
	m_liveList->setSelectionMode(QAbstractItemView::SingleSelection);
	connect(m_liveList, &QListWidget::itemDoubleClicked, this, &FFPlayQtWidget::playSelectedListItem);

	QPushButton *playButton = makePushButton(QStringLiteral("播放到选中画面"), page);
	connect(playButton, &QPushButton::clicked, this, &FFPlayQtWidget::playSelectedListItem);
	QPushButton *removeButton = makePushButton(QStringLiteral("移除选中"), page);
	connect(removeButton, &QPushButton::clicked, this, [this] { removeSelectedListItem(m_liveList); });

	QHBoxLayout *footer = new QHBoxLayout;
	footer->setContentsMargins(0, 0, 0, 0);
	footer->addWidget(playButton, 1);
	footer->addWidget(removeButton);

	QLabel *tip = makeSectionLabel(QStringLiteral("先在右侧点选一个画面，再双击列表里的直播源。"), page);
	tip->setWordWrap(true);

	QVBoxLayout *layout = new QVBoxLayout(page);
	layout->setContentsMargins(0, 0, 0, 0);
	layout->setSpacing(8);
	layout->addLayout(header);
	layout->addWidget(m_liveList, 1);
	layout->addLayout(footer);
	layout->addWidget(tip);
	return page;
}

QWidget *FFPlayQtWidget::buildPlaybackListPage()
{
	// 左侧：录像文件列表
	QWidget *page = new QWidget;

	QPushButton *openButton = makePushButton(QStringLiteral("添加文件"), page);	connect(openButton, &QPushButton::clicked, this, &FFPlayQtWidget::openLocalFiles);
	QPushButton *folderButton = makePushButton(QStringLiteral("打开录像目录"), page);
	connect(folderButton, &QPushButton::clicked, this, &FFPlayQtWidget::openRecordDirectory);

	QLabel *title = makeSectionLabel(QStringLiteral("录像 / 本地文件"), page);
	QHBoxLayout *header = new QHBoxLayout;
	header->setContentsMargins(0, 0, 0, 0);
	header->addWidget(title);
	header->addStretch();
	header->addWidget(openButton);
	header->addWidget(folderButton);

	m_fileList = new QListWidget(page);
	m_fileList->setSelectionMode(QAbstractItemView::SingleSelection);
	// 单击一个录像就在右侧的大画面里播放
	connect(m_fileList, &QListWidget::itemClicked, this, &FFPlayQtWidget::playSelectedListItem);

	QPushButton *playButton = makePushButton(QStringLiteral("播放选中"), page);
	connect(playButton, &QPushButton::clicked, this, &FFPlayQtWidget::playSelectedListItem);
	QPushButton *removeButton = makePushButton(QStringLiteral("移除选中"), page);
	connect(removeButton, &QPushButton::clicked, this, [this] { removeSelectedListItem(m_fileList); });

	QHBoxLayout *listButtons = new QHBoxLayout;
	listButtons->setContentsMargins(0, 0, 0, 0);
	listButtons->addWidget(playButton, 1);
	listButtons->addWidget(removeButton);

	QLabel *tip = makeSectionLabel(QStringLiteral("点击列表里的录像即可在右侧播放。拖动右侧画面下方的进度条，可以跳转到任意时间。"), page);
	tip->setWordWrap(true);

	QVBoxLayout *layout = new QVBoxLayout(page);
	layout->setContentsMargins(0, 0, 0, 0);
	layout->setSpacing(8);
	layout->addLayout(header);
	layout->addWidget(m_fileList, 1);
	layout->addLayout(listButtons);
	layout->addWidget(tip);
	return page;
}

QWidget *FFPlayQtWidget::buildPlaybackPage()
{
	QWidget *page = new QWidget;
	page->setObjectName(QStringLiteral("PlaybackPage"));

	m_playbackPlayer = new VideoPlayer(this);
	m_playbackView = new VideoView(page);
	m_playbackView->setPlayer(m_playbackPlayer);
	// 录像画面上不显示“刷新 / 暂停”浮层按钮，播放操作统一放在下方的控制条里
	m_playbackView->setCellControlsEnabled(false);
	m_playbackView->setHint(QStringLiteral("在左侧列表里点击一个录像文件"));
	// 双击画面进入或退出全屏
	connect(m_playbackView, &VideoView::doubleClicked, this, &FFPlayQtWidget::toggleFullscreen);
	// 关闭录像：停止播放，画面回到空白提示，左侧列表不变
	connect(m_playbackView, &VideoView::closeRequested, this, [this]
	{
		m_playbackPlayer->stop();
		m_playbackView->setTitle(QString());
		setPlaybackInfo(QStringLiteral("已关闭录像"));
	});

	connect(m_playbackPlayer, &VideoPlayer::frameAvailable, m_playbackView, &VideoView::refresh);
	connect(m_playbackPlayer, &VideoPlayer::stateChanged, this, [this]
	{
		updateTransportEnabled();
		updateTransport();
	});
	connect(m_playbackPlayer, &VideoPlayer::mediaLoaded, this, [this] { updateTransport(); });
	connect(m_playbackPlayer, &VideoPlayer::positionChanged, this, [this](qint64 ms)
	{
		m_playbackPosition = ms;
		updateTransport();
	});
	connect(m_playbackPlayer, &VideoPlayer::errorOccurred, this, [this](const QString &message)
	{
		setPlaybackInfo(QStringLiteral("录像播放失败：%1").arg(message));
	});

	// 播放控制条：只属于录像回放页面，位置紧贴在画面下方
	QWidget *controls = new QWidget(page);
	controls->setObjectName(QStringLiteral("PlaybackControls"));
	controls->setFixedHeight(64);

	m_playButton = makePushButton(QStringLiteral("播放"), controls);
	m_playButton->setObjectName(QStringLiteral("TransportBtn"));
	m_playButton->setFixedSize(64, 32);
	m_playButton->setToolTip(QStringLiteral("播放 / 暂停（空格）"));
	connect(m_playButton, &QPushButton::clicked, this, &FFPlayQtWidget::toggleCurrentPlayback);

	m_timeLabel = new QLabel(QStringLiteral("00:00 / 00:00"), controls);
	m_timeLabel->setObjectName(QStringLiteral("TimeText"));
	m_timeLabel->setAlignment(Qt::AlignCenter);
	// 宽度按最长的“时:分:秒 / 时:分:秒”留足，时间刷新时进度条不会左右伸缩
	m_timeLabel->setFixedWidth(170);

	// 录像进度条：带时间刻度，拖动时显示对应的时间，松开后跳转
	m_progress = new RecordingTimeline(controls);
	connect(m_progress, &RecordingTimeline::seekRequested, this, [this](qint64 ms) { m_playbackPlayer->seek(ms); });

	m_muteButton = makePushButton(QStringLiteral("静音"), controls);
	m_muteButton->setObjectName(QStringLiteral("TransportBtn"));
	m_muteButton->setFixedSize(56, 32);
	m_muteButton->setCheckable(true);
	connect(m_muteButton, &QPushButton::toggled, this, [this](bool checked) { m_playbackPlayer->setMuted(checked); });

	m_volume = new QSlider(Qt::Horizontal, controls);
	m_volume->setRange(0, 100);
	m_volume->setValue(80);
	m_volume->setFixedWidth(110);
	m_volume->setCursor(Qt::PointingHandCursor);
	m_volume->setToolTip(QStringLiteral("音量"));
	connect(m_volume, &QSlider::valueChanged, this, [this](int value) { m_playbackPlayer->setVolume(value); });

	// 倍速下拉框：默认 1.0，切换后画面和声音一起变速
	QLabel *speedLabel = new QLabel(QStringLiteral("倍速"), controls);
	speedLabel->setObjectName(QStringLiteral("SectionTitle"));
	m_speedBox = new QComboBox(controls);
	for (double speed : { 0.15, 0.25, 0.5, 1.0, 1.5, 2.0, 2.5, 3.0 })
		m_speedBox->addItem(QString::number(speed, 'f', speed == 1.0 ? 1 : 2) + QStringLiteral("x"), speed);
	m_speedBox->setCurrentIndex(m_speedBox->findData(1.0));
	connect(m_speedBox, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int index)
	{
		m_playbackPlayer->setPlaybackSpeed(m_speedBox->itemData(index).toDouble());
	});

	QHBoxLayout *layout = new QHBoxLayout(controls);
	layout->setContentsMargins(16, 0, 16, 0);
	layout->setSpacing(14);
	layout->addWidget(m_playButton);
	layout->addWidget(m_timeLabel);
	layout->addWidget(m_progress, 1);
	layout->addWidget(speedLabel);
	layout->addWidget(m_speedBox);
	layout->addWidget(m_muteButton);
	layout->addWidget(m_volume);

	QVBoxLayout *pageLayout = new QVBoxLayout(page);
	pageLayout->setContentsMargins(0, 0, 0, 0);
	pageLayout->setSpacing(0);
	pageLayout->addWidget(m_playbackView, 1);
	pageLayout->addWidget(controls);
	return page;
}


void FFPlayQtWidget::setSplit(int count)
{
	m_split = count;
	if (QAbstractButton *button = m_splitGroup->button(count))
		button->setChecked(true);

	// 清空后按新的行列重新排列
	for (int i = 0; i < 3; ++i)
	{
		m_grid->setRowStretch(i, 0);
		m_grid->setColumnStretch(i, 0);
	}
	for (VideoView *view : m_views)
	{
		m_grid->removeWidget(view);
		view->hide();
	}

	const int side = (m_split == 1) ? 1 : (m_split == 4) ? 2 : 3;
	for (int i = 0; i < m_split; ++i)
	{
		m_grid->addWidget(m_views[i], i / side, i % side);
		m_views[i]->show();
	}
	for (int i = 0; i < side; ++i)
	{
		m_grid->setRowStretch(i, 1);
		m_grid->setColumnStretch(i, 1);
	}

	if (m_selected >= m_split)
		m_selected = 0;
	updateSelection();
}

void FFPlayQtWidget::setSelected(int index)
{
	m_selected = index;
	updateSelection();
}

void FFPlayQtWidget::updateSelection()
{
	for (int i = 0; i < 9; ++i)
		m_views[i]->setSelected(i == m_selected && i < m_split);
}

void FFPlayQtWidget::syncViewTitles()
{
	for (int i = 0; i < 9; ++i)
	{
		m_views[i]->setPlayer(m_players[m_playerOfView[i]]);
		m_views[i]->setTitle(m_titles[m_playerOfView[i]]);
	}
}

VideoPlayer *FFPlayQtWidget::selectedPlayer() const
{
	return m_players[m_playerOfView[m_selected]];
}

void FFPlayQtWidget::playSource(const QString &url, const QString &name, bool live)
{
	const int playerIndex = m_playerOfView[m_selected];
	m_titles[playerIndex] = name.isEmpty() ? url : name;
	m_positions[playerIndex] = 0;
	syncViewTitles();
	setPlaybackInfo(QStringLiteral("正在打开 %1").arg(m_titles[playerIndex]));
	m_players[playerIndex]->open(url, live);
	setPlaybackInfo(QStringLiteral("已选择画面 %1，正在打开 %2").arg(m_selected + 1).arg(m_titles[playerIndex]));
}

void FFPlayQtWidget::playFile(const QString &path)
{
	const QString name = QFileInfo(path).fileName();
	m_playbackPosition = 0;
	// 换一个录像时倍速恢复为 1.0（下拉框会随之同步）
	m_speedBox->setCurrentIndex(m_speedBox->findData(1.0));
	m_playbackView->setTitle(name);
	setPlaybackInfo(QStringLiteral("正在打开录像 %1").arg(name));
	m_playbackPlayer->open(path, false);
	updateTransportEnabled();
	updateTransport();
}

void FFPlayQtWidget::stopAll()
{
	for (VideoPlayer *player : m_players)
		player->stop();
	if (m_playbackPlayer)
		m_playbackPlayer->stop();
	setPlaybackInfo(QStringLiteral("已停止全部画面"));
}

void FFPlayQtWidget::toggleFullscreen()
{
	if (isFullScreen())
	{
		showNormal();
		m_fullscreenButton->setText(QStringLiteral("全屏"));
	}
	else
	{
		showFullScreen();
		m_fullscreenButton->setText(QStringLiteral("退出全屏"));
	}
}

void FFPlayQtWidget::enlargeSelectedView()
{
	if (m_enlargedFrom < 0)
	{
		if (m_selected == 0 && m_split == 1)
			return;
		m_enlargedFrom = m_selected;
		m_splitBeforeEnlarge = m_split;
	}
	else
	{
		std::swap(m_playerOfView[0], m_playerOfView[m_enlargedFrom]);
		const int back = m_enlargedFrom;
		m_enlargedFrom = -1;
		syncViewTitles();
		m_selected = back;
		setSplit(m_splitBeforeEnlarge);
		return;
	}

	// 把选中的画面换到第 0 格，再用单画面显示
	std::swap(m_playerOfView[0], m_playerOfView[m_enlargedFrom]);
	syncViewTitles();
	m_selected = 0;
	setSplit(1);
}

void FFPlayQtWidget::toggleCurrentPlayback()
{
	if (m_rightPages->currentIndex() == kPlaybackPageIndex)
		m_playbackPlayer->togglePlay();
	else
		selectedPlayer()->togglePlay();
}

void FFPlayQtWidget::addLiveSource()
{
	bool ok = false;
	const QString url = QInputDialog::getText(this, QStringLiteral("添加直播源"), QStringLiteral("直播地址："),
		QLineEdit::Normal, QStringLiteral("rtsp://"), &ok);
	if (!ok || url.trimmed().isEmpty())
		return;

	const QString name = QInputDialog::getText(this, QStringLiteral("添加直播源"), QStringLiteral("画面名称（留空则显示地址）："),
		QLineEdit::Normal, QString(), &ok);
	const QString title = (ok && !name.trimmed().isEmpty()) ? name.trimmed() : url.trimmed();

	QListWidgetItem *item = new QListWidgetItem(title, m_liveList);
	item->setData(Qt::UserRole, url.trimmed());
	item->setToolTip(url.trimmed());
	m_liveList->setCurrentItem(item);
}

void FFPlayQtWidget::openLocalFiles()
{
	const QStringList files = QFileDialog::getOpenFileNames(this, QStringLiteral("选择视频文件"), QString(),
		QStringLiteral("视频文件 (*.mp4 *.mkv *.avi *.mov *.flv *.ts *.wmv *.webm);;所有文件 (*.*)"));
	addFilesToList(files);
}

void FFPlayQtWidget::openRecordDirectory()
{
	const QString directory = QFileDialog::getExistingDirectory(this, QStringLiteral("选择录像目录"));
	if (directory.isEmpty())
		return;

	QDir dir(directory);
	const QStringList filters = { "*.mp4", "*.mkv", "*.avi", "*.mov", "*.flv", "*.ts", "*.wmv", "*.webm" };
	QStringList files;
	for (const QFileInfo &info : dir.entryInfoList(filters, QDir::Files, QDir::Name))
		files.append(info.absoluteFilePath());
	addFilesToList(files);
	setPlaybackInfo(QStringLiteral("从 %1 加载了 %2 个录像文件").arg(dir.dirName()).arg(files.size()));
}

void FFPlayQtWidget::addFilesToList(const QStringList &files)
{
	for (const QString &file : files)
	{
		const QFileInfo info(file);
		bool exists = false;
		for (int i = 0; i < m_fileList->count(); ++i)
		{
			if (m_fileList->item(i)->data(Qt::UserRole).toString().compare(file, Qt::CaseInsensitive) == 0)
			{
				exists = true;
				break;
			}
		}
		if (exists)
			continue;

		QListWidgetItem *item = new QListWidgetItem(info.fileName(), m_fileList);
		item->setData(Qt::UserRole, file);
		item->setToolTip(file);
		m_fileList->setCurrentItem(item);
	}
}

void FFPlayQtWidget::playSelectedListItem()
{
	QListWidget *list = qobject_cast<QListWidget *>(sender());
	if (!list)
		list = (m_pages->currentIndex() == kLivePageIndex) ? m_liveList : m_fileList;

	const QListWidgetItem *item = list->currentItem();
	if (!item)
	{
		setPlaybackInfo(QStringLiteral("请先在列表里选择一个视频源"));
		return;
	}
	// 录像列表：在录像回放页面的大画面里播放
	if (list == m_fileList)
	{
		playFile(item->data(Qt::UserRole).toString());
		return;
	}
	playSource(item->data(Qt::UserRole).toString(), item->text(), true);
}

void FFPlayQtWidget::removeSelectedListItem(QListWidget *list)
{
	if (QListWidgetItem *item = list->currentItem())
		delete list->takeItem(list->row(item));
}

void FFPlayQtWidget::updateTransportEnabled()
{
	// 控制条只管录像回放页面自己的播放器
	const bool running = m_playbackPlayer->state() != VideoPlayer::Stopped;
	m_progress->setEnabled(running);
	m_playButton->setEnabled(running);
	m_muteButton->setEnabled(running);
	m_volume->setEnabled(running);
}

void FFPlayQtWidget::updateTransport()
{
	const bool running = m_playbackPlayer->state() != VideoPlayer::Stopped;
	const qint64 duration = running ? m_playbackPlayer->durationMs() : 0;
	const qint64 position = running ? m_playbackPosition : 0;

	m_progress->setDuration(duration);
	m_progress->setPosition(position);
	m_timeLabel->setText(QStringLiteral("%1 / %2").arg(formatTime(position), formatTime(duration)));

	if (!running)
	{
		m_playButton->setText(QStringLiteral("播放"));
		m_muteButton->setChecked(false);
		return;
	}
	m_playButton->setText(m_playbackPlayer->state() == VideoPlayer::Playing ? QStringLiteral("暂停") : QStringLiteral("播放"));
	m_muteButton->setChecked(m_playbackPlayer->isMuted());
	m_volume->blockSignals(true);
	m_volume->setValue(m_playbackPlayer->volume());
	m_volume->blockSignals(false);
}

void FFPlayQtWidget::setPlaybackInfo(const QString &text)
{
	if (m_statusLabel)
		m_statusLabel->setText(text);
}

void FFPlayQtWidget::openFile(const QString &path)
{
	m_pages->setCurrentIndex(kPlaybackPageIndex);
	m_rightPages->setCurrentIndex(kPlaybackPageIndex);
	addFilesToList(QStringList{ path });
	for (int i = 0; i < m_fileList->count(); ++i)
	{
		QListWidgetItem *item = m_fileList->item(i);
		if (item->data(Qt::UserRole).toString().compare(path, Qt::CaseInsensitive) == 0)
		{
			m_fileList->setCurrentItem(item);
			playFile(path);
			return;
		}
	}
}

void FFPlayQtWidget::showEvent(QShowEvent *event)
{
	QWidget::showEvent(event);
	if (!m_nativeResizeEnabled)
	{
		m_nativeResizeEnabled = true;
		enableNativeResize();
		if (QScreen *screen = QApplication::primaryScreen())
		{
			const QRect available = screen->availableGeometry();
			// 默认尺寸在屏幕上放不下时（例如高缩放比），按可用区域缩小
			if (width() > available.width() * 0.9 || height() > available.height() * 0.9)
				resize(int(available.width() * 0.8), int(available.height() * 0.85));
			move(available.center() - rect().center());
		}
	}
}

void FFPlayQtWidget::changeEvent(QEvent *event)
{
	QWidget::changeEvent(event);
	if (event->type() == QEvent::WindowStateChange)
		m_titleBar->setWindowMaximized(isMaximized());
}

void FFPlayQtWidget::keyPressEvent(QKeyEvent *event)
{
	if (event->key() == Qt::Key_F || event->key() == Qt::Key_F11)
	{
		toggleFullscreen();
		return;
	}
	if (event->key() == Qt::Key_Escape && isFullScreen())
	{
		toggleFullscreen();
		return;
	}
	if (event->key() == Qt::Key_Space)
	{
		toggleCurrentPlayback();
		return;
	}
	// 录像回放页面：左右方向键前后跳转 5 秒
	if (m_rightPages->currentIndex() == kPlaybackPageIndex && (event->key() == Qt::Key_Left || event->key() == Qt::Key_Right)
		&& m_progress->isEnabled())
	{
		const qint64 delta = (event->key() == Qt::Key_Right ? 5000 : -5000);
		m_playbackPlayer->seek(qBound<qint64>(0, m_playbackPosition + delta, m_playbackPlayer->durationMs()));
		return;
	}
	QWidget::keyPressEvent(event);
}

void FFPlayQtWidget::closeEvent(QCloseEvent *event)
{
	stopAll();
	QWidget::closeEvent(event);
}

#ifdef Q_OS_WIN
void FFPlayQtWidget::enableNativeResize()
{
	// 无边框窗口默认不能拖边框调整大小，这里恢复系统级的边框拉伸能力
	HWND hwnd = reinterpret_cast<HWND>(winId());
	LONG_PTR style = GetWindowLongPtr(hwnd, GWL_STYLE);
	SetWindowLongPtr(hwnd, GWL_STYLE, style | WS_THICKFRAME | WS_CAPTION | WS_MAXIMIZEBOX | WS_MINIMIZEBOX);
	SetWindowPos(hwnd, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
}
#else
void FFPlayQtWidget::enableNativeResize()
{
}
#endif

void FFPlayQtWidget::applyStyle()
{
	qApp->setStyleSheet(QString::fromUtf8(kAppStyle));
}

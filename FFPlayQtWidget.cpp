#include "FFPlayQtWidget.h"

#include "TitleBar.h"
#include "../Player/VideoPlayer.h"
#include "../Player/VideoView.h"

#include <QApplication>
#include <QButtonGroup>
#include <QCloseEvent>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QKeyEvent>
#include <QLabel>
#include <QListWidget>
#include <QPushButton>
#include <QScreen>
#include <QSlider>
#include <QStackedWidget>
#include <QVBoxLayout>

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

// 深色监控风格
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
QLabel#TimeText { color: #9fb0c3; font-size: 12px; }
)";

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
	connect(tabGroup, &QButtonGroup::idClicked, this, [this](int index) { m_pages->setCurrentIndex(index); });

	m_pages = new QStackedWidget(sidePanel);
	m_pages->addWidget(buildLivePage());
	m_pages->addWidget(buildPlaybackPage());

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

	// 右侧：工具栏 + 视频墙 + 状态栏
	QWidget *column = new QWidget(this);
	QWidget *toolbar = buildToolbar();

	QWidget *gridHost = new QWidget(column);
	m_grid = new QGridLayout(gridHost);
	m_grid->setContentsMargins(6, 6, 6, 6);
	m_grid->setSpacing(6);

	for (int i = 0; i < 9; ++i)
	{
		m_players[i] = new VideoPlayer(this);
		m_views[i] = new VideoView(gridHost);
		m_views[i]->setHint(i == 0 ? QStringLiteral("双击左侧列表播放") : QString());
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
		connect(m_players[i], &VideoPlayer::stateChanged, this, [this, index, refreshBoundViews]
		{
			refreshBoundViews();
			if (selectedPlayer() == m_players[index])
			{
				updateTransportEnabled();
				updateTransport();
			}
		});
		connect(m_players[i], &VideoPlayer::mediaLoaded, this, [this](qint64) { updateTransport(); });
		connect(m_players[i], &VideoPlayer::positionChanged, this, [this, index](qint64 ms)
		{
			m_positions[index] = ms;
			if (selectedPlayer() == m_players[index])
				updateTransport();
		});
		connect(m_players[i], &VideoPlayer::errorOccurred, this, [this, index](const QString &message)
		{
			setPlaybackInfo(QStringLiteral("画面 %1 播放失败：%2").arg(index + 1).arg(message));
		});

		connect(m_views[i], &VideoView::clicked, this, [this, index] { setSelected(index); });
		connect(m_views[i], &VideoView::doubleClicked, this, [this, index]
		{
			setSelected(index);
			enlargeSelectedView();
		});
	}
	m_views[i_placeholder];
	syncViewTitles();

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
	columnLayout->addWidget(toolbar);
	columnLayout->addWidget(gridHost, 1);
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
	connect(m_splitGroup, &QButtonGroup::idClicked, this, [this](int count)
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
	playButton->setObjectName(QStringLiteral("PrimaryButton"));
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

QWidget *FFPlayQtWidget::buildPlaybackPage()
{
	QWidget *page = new QWidget;

	QPushButton *openButton = makePushButton(QStringLiteral("添加文件"), page);
	connect(openButton, &QPushButton::clicked, this, &FFPlayQtWidget::openLocalFiles);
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
	connect(m_fileList, &QListWidget::itemDoubleClicked, this, &FFPlayQtWidget::playSelectedListItem);

	QPushButton *playButton = makePushButton(QStringLiteral("播放到选中画面"), page);
	connect(playButton, &QPushButton::clicked, this, &FFPlayQtWidget::playSelectedListItem);
	QPushButton *removeButton = makePushButton(QStringLiteral("移除选中"), page);
	connect(removeButton, &QPushButton::clicked, this, [this] { removeSelectedListItem(m_fileList); });

	QHBoxLayout *listButtons = new QHBoxLayout;
	listButtons->setContentsMargins(0, 0, 0, 0);
	listButtons->addWidget(playButton, 1);
	listButtons->addWidget(removeButton);

	// 播放控制条，作用于当前选中的画面
	m_playButton = makePushButton(QStringLiteral("播放"), page);
	m_playButton->setFixedWidth(60);
	connect(m_playButton, &QPushButton::clicked, this, &FFPlayQtWidget::toggleSelectedPlayback);

	m_progress = new QSlider(Qt::Horizontal, page);
	m_progress->setRange(0, 0);
	m_progress->setCursor(Qt::PointingHandCursor);
	connect(m_progress, &QSlider::sliderReleased, this, [this]
	{
		if (VideoPlayer *player = selectedPlayer())
			player->seek(qint64(m_progress->value()) * 1000);
	});

	m_timeLabel = new QLabel(QStringLiteral("00:00 / 00:00"), page);
	m_timeLabel->setObjectName(QStringLiteral("TimeText"));

	m_muteButton = makePushButton(QStringLiteral("静音"), page);
	m_muteButton->setFixedWidth(56);
	connect(m_muteButton, &QPushButton::clicked, this, [this](bool checked)
	{
		if (VideoPlayer *player = selectedPlayer())
			player->setMuted(checked);
	});
	m_muteButton->setCheckable(true);

	m_volume = new QSlider(Qt::Horizontal, page);
	m_volume->setRange(0, 100);
	m_volume->setValue(80);
	m_volume->setFixedWidth(80);
	m_volume->setCursor(Qt::PointingHandCursor);
	connect(m_volume, &QSlider::valueChanged, this, [this](int value)
	{
		if (VideoPlayer *player = selectedPlayer())
			player->setVolume(value);
	});

	QHBoxLayout *transport = new QHBoxLayout;
	transport->setContentsMargins(0, 0, 0, 0);
	transport->setSpacing(8);
	transport->addWidget(m_playButton);
	transport->addWidget(m_progress, 1);
	transport->addWidget(m_timeLabel);
	transport->addWidget(m_muteButton);
	 Stm_volume);

	QLabel *tip = makeSectionLabel(QStringLiteral("进度条只对录像文件有效，直播画面没有进度。"), page);
	tip->setWordWrap(true);

	QVBoxLayout *layout = new QVBoxLayout(page);
	layout->setContentsMargins(0, 0, 0, 0);
	layout->setSpacing(8);
	layout->addLayout(header);
	layout->addWidget(m_fileList, 1);
	layout->addLayout(listButtons);
	layout->addLayout(transport);
	layout->addWidget(tip);
	return page;
}

void FFPlayQtWidget::applyStyle()
{
	qApp->setStyleSheet(QString::fromUtf8(kAppStyle));
}

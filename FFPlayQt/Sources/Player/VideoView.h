#pragma once

#include <QImage>
#include <QPushButton>
#include <QTimer>
#include <QWidget>

#include "VideoPlayer.h"

/**
 * 视频画面：把播放器的最新一帧按原始比例画在黑色背景上，并叠加标题、状态和当前时间。
 * 没有画面时显示占位提示文字；等待画面时显示“缓冲中”。
 * 鼠标移入后右上角出现“刷新”和“暂停/恢复”按钮，只作用于这一个画面。
 */
class VideoView : public QWidget
{
	Q_OBJECT

public:
	explicit VideoView(QWidget *parent = nullptr);

	void setPlayer(VideoPlayer *player);
	VideoPlayer *player() const;
	void setTitle(const QString &title);
	void setSelected(bool selected);
	void setHint(const QString &hint);
	// 是否显示画面右上角的“刷新 / 暂停”浮层按钮（视频墙默认显示，录像回放的大画面关闭）
	void setCellControlsEnabled(bool enabled);

signals:
	void clicked();
	void doubleClicked();
	// 点击了画面右上角的“关闭”按钮，由上层决定停止哪一个播放器
	void closeRequested();

public slots:
	void refresh();
	void setBuffering(bool buffering);

protected:
	void paintEvent(QPaintEvent *event) override;
	void resizeEvent(QResizeEvent *event) override;
	void mousePressEvent(QMouseEvent *event) override;
	void mouseDoubleClickEvent(QMouseEvent *event) override;
	void enterEvent(QEvent *event) override;
	void leaveEvent(QEvent *event) override;

private:
	void paintPlaceholder(QPainter &painter, const QRect &rect);
	void paintOverlay(QPainter &painter, const QRect &rect, const QRect &videoRect);
	void paintTitle(QPainter &painter, const QRect &rect, VideoPlayer::State state);
	void paintSelectionBorder(QPainter &painter, const QRect &rect);
	void paintBuffering(QPainter &painter, const QRect &rect);
	void updateToolbar();

	VideoPlayer *m_player = nullptr;
	QString m_title;
	QString m_hint;
	bool m_selected = false;
	bool m_cellControlsEnabled = true;

	// 画面右上角的操作按钮，鼠标移入画面时显示
	QPushButton *m_reloadButton = nullptr;
	QPushButton *m_playButton = nullptr;
	// 画面右上角的“关闭”按钮：画面正在播放时一直显示
	QPushButton *m_closeButton = nullptr;
	bool m_hovered = false;

	// “缓冲中”提示
	bool m_buffering = false;
	QTimer *m_bufferTimer = nullptr;
	int m_bufferTick = 0;
	QString m_bufferText = QStringLiteral("缓冲中");
	// 播放失败的原因，显示在占位画面上
	QString m_errorText;

	QImage m_frame;
	QImage m_scaled;
	QSize m_scaledFor;
};

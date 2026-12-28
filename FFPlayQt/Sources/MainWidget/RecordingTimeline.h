#pragma once

#include <QWidget>

/**
 * 录像进度条：显示录像的总时长、当前播放位置，以及按时间均匀分布的刻度和时间标记。
 * 鼠标移到进度条上时，鼠标上方显示对应时间的气泡；
 * 按下并拖动时手柄跟随鼠标，松开后跳转到对应的时间点。
 * 左下角显示开始时间（00:00），右下角显示录像总时长。
 */
class RecordingTimeline : public QWidget
{
	Q_OBJECT

public:
	explicit RecordingTimeline(QWidget *parent = nullptr);

	// 录像总时长（毫秒）。为 0 时进度条保持空白。
	void setDuration(qint64 durationMs);
	// 当前播放位置（毫秒）。拖动过程中不会被外部更新打断。
	void setPosition(qint64 positionMs);

signals:
	// 鼠标正在进度条上移动或者拖动时发出，targetMs 为对应的时间点
	void positionHovered(qint64 targetMs);
	// 用户松开鼠标，要求跳转到 targetMs
	void seekRequested(qint64 targetMs);

protected:
	void paintEvent(QPaintEvent *event) override;
	void mousePressEvent(QMouseEvent *event) override;
	void mouseMoveEvent(QMouseEvent *event) override;
	void mouseReleaseEvent(QMouseEvent *event) override;
	void leaveEvent(QEvent *event) override;
	QSize sizeHint() const override;

private:
	qint64 positionAt(int x) const;
	qint64 tickStep() const;

	qint64 m_durationMs = 0;
	qint64 m_positionMs = 0;
	qint64 m_previewMs = 0;
	bool m_dragging = false;
	bool m_hovered = false;
	int m_hoverX = 0;
};

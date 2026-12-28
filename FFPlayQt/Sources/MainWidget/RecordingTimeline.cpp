#include "RecordingTimeline.h"

#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>

namespace {

const int kHandleRadius = 8;   // 圆形手柄的半径
const int kTrackY = 27;        // 轨道的纵坐标
const int kTrackHeight = 6;    // 轨道的粗细
const int kBubbleHeight = 20;  // 悬停时间气泡的高度

QString formatTime(qint64 ms)
{
	const qint64 total = qMax<qint64>(ms, 0) / 1000;
	const qint64 h = total / 3600;
	const qint64 m = (total % 3600) / 60;
	const qint64 s = total % 60;

	if (h > 0)
		return QStringLiteral("%1:%2:%3").arg(h, 2, 10, QChar('0')).arg(m, 2, 10, QChar('0')).arg(s, 2, 10, QChar('0'));
	return QStringLiteral("%1:%2").arg(m, 2, 10, QChar('0')).arg(s, 2, 10, QChar('0'));
}

} // namespace

RecordingTimeline::RecordingTimeline(QWidget *parent)
	: QWidget(parent)
{
	setCursor(Qt::PointingHandCursor);
	setMouseTracking(true);
	setFocusPolicy(Qt::NoFocus);
	// 高度：上面是悬停时间气泡，中间是轨道，下面是时间标记
	setFixedHeight(56);
}

QSize RecordingTimeline::sizeHint() const
{
	return QSize(320, 56);
}

void RecordingTimeline::setDuration(qint64 durationMs)
{
	if (m_durationMs == durationMs)
		return;
	m_durationMs = qMax<qint64>(durationMs, 0);
	update();
}

void RecordingTimeline::setPosition(qint64 positionMs)
{
	if (m_dragging)
		return;
	positionMs = qBound<qint64>(0, positionMs, m_durationMs);
	if (m_positionMs == positionMs)
		return;
	m_positionMs = positionMs;
	update();
}

qint64 RecordingTimeline::positionAt(int x) const
{
	const QRect track = rect().adjusted(kHandleRadius, 0, -kHandleRadius, 0);
	if (track.width() <= 0)
		return 0;

	const double ratio = qBound(0.0, double(x - track.left()) / track.width(), 1.0);
	return qint64(ratio * m_durationMs);
}

/* 选择刻度间隔：相邻两个时间标记之间至少留出约 80 像素 */
qint64 RecordingTimeline::tickStep() const
{
	static const qint64 steps[] = {
		1000, 2000, 5000, 10000, 15000, 30000,
		60000, 120000, 300000, 600000, 1800000, 3600000,
		7200000, 3 * 3600000, 6 * 3600000, 12 * 3600000, 86400000,
		2 * 86400000LL, 7 * 86400000LL
	};
	const int width = rect().width() - 2 * kHandleRadius;
	const double pixelsPerMs = width > 0 ? double(width) / qMax<qint64>(m_durationMs, 1) : 0.0;

	for (qint64 step : steps)
	{
		if (step * pixelsPerMs >= 80)
			return step;
	}
	return steps[sizeof(steps) / sizeof(steps[0]) - 1];
}

void RecordingTimeline::paintEvent(QPaintEvent *)
{
	QPainter painter(this);
	painter.setRenderHint(QPainter::Antialiasing);
	painter.setRenderHint(QPainter::SmoothPixmapTransform);

	const QRect full = rect();
	// 左右各留出一个手柄的宽度，保证手柄在两端时不会被裁掉
	const QRect track(full.left() + kHandleRadius, kTrackY - kTrackHeight / 2, full.width() - 2 * kHandleRadius, kTrackHeight);

	const bool enabled = isEnabled() && m_durationMs > 0;
	const qint64 shown = m_dragging ? m_previewMs : m_positionMs;
	const double ratio = m_durationMs > 0 ? double(shown) / m_durationMs : 0.0;
	const int handleX = track.left() + qRound(ratio * track.width());

	// 轨道底色和已经播放的部分
	painter.setPen(Qt::NoPen);
	painter.setBrush(enabled ? QColor(52, 63, 80) : QColor(38, 47, 60));
	painter.drawRoundedRect(track, kTrackHeight / 2, kTrackHeight / 2);
	if (enabled && shown > 0)
	{
		QRect played(track.left(), track.y(), qMax(handleX - track.left(), 1), track.height());
		painter.setBrush(QColor(34, 211, 238));
		painter.drawRoundedRect(played, kTrackHeight / 2, kTrackHeight / 2);
	}

	// 悬停位置的竖线和时间气泡，让用户知道鼠标对应到哪个时间点
	if (enabled && m_hovered)
	{
		const qint64 hoverMs = m_dragging ? m_previewMs : positionAt(m_hoverX);
		painter.setPen(QPen(QColor(226, 232, 240, 200), 1));
		painter.drawLine(QPoint(m_hoverX, kTrackY - 10), QPoint(m_hoverX, kTrackY + 10));

		const QString text = formatTime(hoverMs);
		const int textWidth = painter.fontMetrics().horizontalAdvance(text);
		const int bubbleWidth = qMax(textWidth + 16, 48);
		// 气泡跟着鼠标，但不超出进度条左右边界
		const int bubbleX = qBound(full.left(), m_hoverX - bubbleWidth / 2, full.right() - bubbleWidth);
		const QRectF bubble(bubbleX, 1, bubbleWidth, kBubbleHeight);
		painter.setPen(Qt::NoPen);
		painter.setBrush(QColor(34, 211, 238));
		painter.drawRoundedRect(bubble, 4, 4);
		painter.setPen(QColor(8, 12, 18));
		painter.drawText(bubble, Qt::AlignCenter, text);
	}

	// 刻度和时间标记
	painter.setPen(QPen(QColor(100, 116, 139), 1));
	painter.setBrush(Qt::NoBrush);
	const qint64 step = tickStep();
	if (enabled)
	{
		for (qint64 t = 0; t <= m_durationMs; t += step)
		{
			const int x = track.left() + qRound(double(t) / m_durationMs * track.width());
			painter.drawLine(QPoint(x, kTrackY + 6), QPoint(x, kTrackY + 11));
		}
	}

	painter.setPen(QColor(148, 163, 184));
	const int textTop = kTrackY + 13;
	// 开始时间总是 00:00
	painter.drawText(QRect(track.left() - kHandleRadius, textTop, 60, 18), Qt::AlignLeft | Qt::AlignTop, formatTime(0));
	if (enabled)
	{
		for (qint64 t = step; t < m_durationMs; t += step)
		{
			const int x = track.left() + qRound(double(t) / m_durationMs * track.width());
			painter.drawText(QRect(x - 40, textTop, 80, 18), Qt::AlignHCenter | Qt::AlignTop, formatTime(t));
		}
	}
	// 结束时间显示录像总时长，靠右对齐
	const QString endText = formatTime(m_durationMs);
	const int endWidth = painter.fontMetrics().horizontalAdvance(endText);
	painter.drawText(QRect(track.right() + kHandleRadius - endWidth, textTop, endWidth, 18), Qt::AlignLeft | Qt::AlignTop, endText);

	// 手柄：白色外圈 + 青色圆心，拖动时变成纯白，保证在深色背景上足够显眼
	if (enabled)
	{
		painter.setPen(QPen(QColor(255, 255, 255, m_dragging ? 255 : 200), 2));
		painter.setBrush(m_dragging ? QColor(255, 255, 255) : QColor(34, 211, 238));
		painter.drawEllipse(QPoint(handleX, kTrackY), kHandleRadius, kHandleRadius);
	}
}

void RecordingTimeline::mousePressEvent(QMouseEvent *event)
{
	if (event->button() != Qt::LeftButton || !isEnabled() || m_durationMs <= 0)
	{
		QWidget::mousePressEvent(event);
		return;
	}

	m_dragging = true;
	m_hovered = true;
	m_hoverX = event->pos().x();
	m_previewMs = positionAt(m_hoverX);
	update();
	emit positionHovered(m_previewMs);
}

void RecordingTimeline::mouseMoveEvent(QMouseEvent *event)
{
	m_hovered = true;
	m_hoverX = event->pos().x();
	if (m_dragging)
	{
		m_previewMs = positionAt(m_hoverX);
		emit positionHovered(m_previewMs);
	}
	update();
}

void RecordingTimeline::mouseReleaseEvent(QMouseEvent *event)
{
	if (!m_dragging || event->button() != Qt::LeftButton)
	{
		QWidget::mouseReleaseEvent(event);
		return;
	}

	// 松开鼠标时才真正跳转，避免拖动过程中反复触发
	m_dragging = false;
	const qint64 target = positionAt(event->pos().x());
	m_previewMs = target;
	update();
	emit seekRequested(target);
}

void RecordingTimeline::leaveEvent(QEvent *event)
{
	m_hovered = false;
	update();
	QWidget::leaveEvent(event);
}

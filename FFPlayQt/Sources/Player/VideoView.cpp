#include "VideoView.h"

#include "VideoPlayer.h"

#include <QDateTime>
#include <QEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QResizeEvent>
#include <QStyle>

VideoView::VideoView(QWidget *parent)
	: QWidget(parent)
{
	setMinimumSize(120, 90);
	setAutoFillBackground(false);

	// 画面内的操作按钮：半透明深色，鼠标移入画面时显示
	const auto makeButton = [this](const QString &text)
	{
		QPushButton *button = new QPushButton(text, this);
		button->setObjectName(QStringLiteral("cellButton"));
		button->setCursor(Qt::PointingHandCursor);
		button->setFocusPolicy(Qt::NoFocus);
		button->hide();
		return button;
	};
	m_reloadButton = makeButton(QStringLiteral("刷新"));
	m_playButton = makeButton(QStringLiteral("暂停"));
	connect(m_reloadButton, &QPushButton::clicked, this, [this] { if (m_player) m_player->reload(); });
	connect(m_playButton, &QPushButton::clicked, this, [this] { if (m_player) m_player->togglePlay(); });
	m_closeButton = makeButton(QStringLiteral("关闭"));
	m_closeButton->setToolTip(QStringLiteral("关闭这个画面"));
	connect(m_closeButton, &QPushButton::clicked, this, &VideoView::closeRequested);

	// “缓冲中”提示的转圈动画
	m_bufferTimer = new QTimer(this);
	m_bufferTimer->setInterval(120);
	connect(m_bufferTimer, &QTimer::timeout, this, [this] { ++m_bufferTick; update(); });
}

void VideoView::setPlayer(VideoPlayer *player)
{
	if (m_player)
		disconnect(m_player, nullptr, this, nullptr);
	m_player = player;
	m_frame = QImage();
	m_scaled = QImage();
	if (m_player)
	{
		connect(m_player, &VideoPlayer::bufferingChanged, this, &VideoView::setBuffering);
		// 重连期间提示文字改为“重连中 n/m”
		connect(m_player, &VideoPlayer::reconnecting, this, [this](int attempt, int total)
		{
			m_bufferText = QStringLiteral("重连中 %1/%2").arg(attempt).arg(total);
			update();
		});
		// 出错后在画面上显示原因，重新播放或者刷新时清除
		connect(m_player, &VideoPlayer::errorOccurred, this, [this](const QString &message)
		{
			m_errorText = message;
			m_bufferText = QStringLiteral("缓冲中");
			update();
		});
		connect(m_player, &VideoPlayer::stateChanged, this, [this](int state)
		{
			if (state != VideoPlayer::Stopped)
				m_errorText.clear();
			updateToolbar();
			update();
		});
		setBuffering(m_player->isBuffering());
	}
	updateToolbar();
	refresh();
}

VideoPlayer *VideoView::player() const
{
	return m_player;
}

void VideoView::setTitle(const QString &title)
{
	m_title = title;
	update();
}

void VideoView::setSelected(bool selected)
{
	if (m_selected == selected)
		return;
	m_selected = selected;
	update();
}

void VideoView::setHint(const QString &hint)
{
	m_hint = hint;
	update();
}

void VideoView::refresh()
{
	if (m_player)
	{
		QImage frame;
		if (m_player->takeFrame(frame))
		{
			m_frame = frame;
			m_scaled = QImage();
		}
	}
	update();
}

void VideoView::setCellControlsEnabled(bool enabled)
{
	m_cellControlsEnabled = enabled;
	updateToolbar();
}

void VideoView::setBuffering(bool buffering)
{
	m_buffering = buffering;
	if (!buffering)
		m_bufferText = QStringLiteral("缓冲中");
	if (buffering)
		m_bufferTimer->start();
	else
		m_bufferTimer->stop();
	update();
}

void VideoView::updateToolbar()
{
	const bool running = m_player && m_player->state() != VideoPlayer::Stopped;

	// “关闭”是唯一的停止入口：只要画面正在播放就一直显示，不需要把鼠标移上去
	m_closeButton->setVisible(running);

	const bool visible = running && m_cellControlsEnabled && (m_hovered || m_selected);
	m_reloadButton->setVisible(visible);
	m_playButton->setVisible(visible);
	m_playButton->setText(m_player && m_player->state() == VideoPlayer::Paused ? QStringLiteral("恢复") : QStringLiteral("暂停"));
}

void VideoView::resizeEvent(QResizeEvent *event)
{
	QWidget::resizeEvent(event);
	// 按钮放在画面右上角，从右往左依次是关闭、暂停、刷新，避开左边的标题
	const int y = 8;
	const int playWidth = 52;
	m_closeButton->setGeometry(width() - playWidth - 8, y, playWidth, 24);
	m_playButton->setGeometry(width() - playWidth - 8 - 52 - 6, y, playWidth, 24);
	m_reloadButton->setGeometry(width() - playWidth - 8 - 52 - 6 - 52 - 6, y, 52, 24);
}

void VideoView::enterEvent(QEvent *event)
{
	QWidget::enterEvent(event);
	m_hovered = true;
	updateToolbar();
}

void VideoView::leaveEvent(QEvent *event)
{
	QWidget::leaveEvent(event);
	// 鼠标移到按钮上时画面本身也会收到离开事件，稍等片刻再确认是否真的移出
	QTimer::singleShot(200, this, [this]
	{
		m_hovered = underMouse();
		updateToolbar();
	});
}

void VideoView::paintEvent(QPaintEvent *)
{
	QPainter painter(this);
	painter.setRenderHint(QPainter::Antialiasing);
	painter.setRenderHint(QPainter::SmoothPixmapTransform);

	const QRect rect = this->rect();
	painter.fillRect(rect, QColor(5, 8, 12));

	if (m_frame.isNull() || !m_player || m_player->state() == VideoPlayer::Stopped)
	{
		paintPlaceholder(painter, rect);
		if (m_buffering)
			paintBuffering(painter, rect);
		paintSelectionBorder(painter, rect);
		return;
	}

	// 缩放结果按画面尺寸缓存，避免每一帧都重新做高质量缩放
	if (m_scaled.isNull() || m_scaledFor != rect.size())
	{
		m_scaled = m_frame.scaled(rect.size(), Qt::KeepAspectRatio, Qt::SmoothTransformation);
		m_scaledFor = rect.size();
	}

	const QRect target = QStyle::alignedRect(Qt::LeftToRight, Qt::AlignCenter, m_scaled.size(), rect);
	painter.drawImage(target, m_scaled);

	paintOverlay(painter, rect, target);
	if (m_buffering)
		paintBuffering(painter, rect);
	paintSelectionBorder(painter, rect);
}

void VideoView::paintBuffering(QPainter &painter, const QRect &rect)
{
	// 半透明圆角底板上画一个转动的圆环和提示文字
	const int boxWidth = 132;
	const int boxHeight = 76;
	const QRectF box(rect.center().x() - boxWidth / 2.0, rect.center().y() - boxHeight / 2.0, boxWidth, boxHeight);

	painter.setPen(Qt::NoPen);
	painter.setBrush(QColor(8, 12, 18, 170));
	painter.drawRoundedRect(box, 12, 12);

	// 圆环大部分是暗色，亮色的一段随时间转动
	const QRectF ring(box.center().x() - 13, box.top() + 10, 26, 26);
	QPen ringPen(QColor(71, 85, 105));
	ringPen.setWidthF(3.0);
	painter.setPen(ringPen);
	painter.drawEllipse(ring);

	QPen arcPen(QColor(34, 211, 238));
	arcPen.setWidthF(3.0);
	arcPen.setCapStyle(Qt::RoundCap);
	painter.setPen(arcPen);
	painter.drawArc(ring, -(m_bufferTick * 40) * 16, 100 * 16);

	painter.setPen(Qt::white);
	painter.drawText(QRectF(box.left(), ring.bottom() + 4, boxWidth, 24), Qt::AlignHCenter | Qt::AlignVCenter, m_bufferText);
}

void VideoView::paintSelectionBorder(QPainter &painter, const QRect &rect)
{
	if (!m_selected)
		return;

	QPen pen(QColor(34, 211, 238));
	pen.setWidth(2);
	painter.setPen(pen);
	painter.setBrush(Qt::NoBrush);
	painter.drawRect(rect.adjusted(1, 1, -2, -2));
}

void VideoView::paintPlaceholder(QPainter &painter, const QRect &rect)
{
	QPen pen(QColor(255, 255, 255, 255));
	pen.setWidthF(2.0);
	pen.setColor(QColor(52, 66, 82));
	painter.setPen(pen);
	painter.setBrush(Qt::NoBrush);

	// 一个简化的摄像头图形
	const QPointF center = rect.center();
	const double unit = qBound(16.0, double(rect.width()) / 14.0, 44.0);
	QPainterPath icon;
	icon.addRoundedRect(QRectF(center.x() - unit * 1.5, center.y() - unit * 0.9, unit * 2.2, unit * 1.5), unit * 0.25, unit * 0.25);
	QPolygonF lens;
	lens << QPointF(center.x() + unit * 0.7, center.y() - unit * 0.35) << QPointF(center.x() + unit * 1.5, center.y() - unit * 0.8)
		<< QPointF(center.x() + unit * 1.5, center.y() + unit * 0.2) << QPointF(center.x() + unit * 0.7, center.y() - unit * 0.25);
	painter.drawPath(icon);
	painter.drawPolygon(lens);

	painter.setPen(QColor(120, 136, 156));
	painter.drawText(QRect(rect.left(), int(center.y() + unit * 1.3), rect.width(), 30), Qt::AlignHCenter | Qt::AlignTop,
		m_hint.isEmpty() ? QStringLiteral("无信号") : m_hint);

	// 播放失败时，把原因显示在画面中央偏下的位置
	if (!m_errorText.isEmpty())
	{
		painter.setPen(QColor(248, 113, 113));
		painter.drawText(QRect(rect.left() + 12, int(center.y() + unit * 1.3) + 28, rect.width() - 24, 44),
			Qt::AlignHCenter | Qt::AlignTop | Qt::TextWordWrap, m_errorText);
	}

	if (!m_title.isEmpty())
	{
		paintTitle(painter, rect, VideoPlayer::Stopped);
	}
}

void VideoView::paintOverlay(QPainter &painter, const QRect &rect, const QRect &videoRect)
{
	// 信息条画在画面范围内，黑边上不显示
	const int band = qMin(30, videoRect.height() / 4);
	if (band < 18)
		return;

	QLinearGradient gradient(0, videoRect.top(), 0, videoRect.top() + band * 2);
	gradient.setColorAt(0.0, QColor(0, 0, 0, 170));
	gradient.setColorAt(1.0, QColor(0, 0, 0, 0));
	painter.fillRect(QRect(videoRect.left(), videoRect.top(), videoRect.width(), band * 2), gradient);

	QLinearGradient bottom(0, videoRect.bottom() - band * 2, 0, videoRect.bottom());
	bottom.setColorAt(0.0, QColor(0, 0, 0, 0));
	bottom.setColorAt(1.0, QColor(0, 0, 0, 170));
	painter.fillRect(QRect(videoRect.left(), videoRect.bottom() - band * 2, videoRect.width(), band * 2), bottom);

	paintTitle(painter, videoRect, m_player->state());

	painter.setPen(Qt::white);
	const QString text = QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"));
	painter.drawText(videoRect.adjusted(10, 0, -10, -6), Qt::AlignLeft | Qt::AlignBottom, text);
}

void VideoView::paintTitle(QPainter &painter, const QRect &rect, VideoPlayer::State state)
{
	QColor dotColor = QColor(140, 150, 162);
	QString text = m_title;
	if (state == VideoPlayer::Playing)
	{
		dotColor = QColor(52, 211, 153);
		if (m_player->isLive())
			text.prepend(QStringLiteral("LIVE  "));
	}
	else if (state == VideoPlayer::Paused)
	{
		dotColor = QColor(251, 191, 36);
		text.prepend(QStringLiteral("已暂停  "));
	}

	const int band = 22;
	QLinearGradient gradient(0, rect.top(), 0, rect.top() + band * 2);
	gradient.setColorAt(0.0, QColor(0, 0, 0, 150));
	gradient.setColorAt(1.0, QColor(0, 0, 0, 0));
	painter.fillRect(QRect(rect.left(), rect.top(), rect.width(), band * 2), gradient);

	painter.setPen(Qt::NoPen);
	painter.setBrush(dotColor);
	painter.drawEllipse(QPointF(rect.left() + 13, rect.top() + band / 2.0 + 1), 4, 4);

	painter.setPen(Qt::white);
	const QRect textRect = rect.adjusted(24, 0, -10, 0);
	painter.drawText(QRect(textRect.left(), rect.top(), textRect.width(), band), Qt::AlignLeft | Qt::AlignVCenter,
		painter.fontMetrics().elidedText(text, Qt::ElideRight, textRect.width()));
}

void VideoView::mousePressEvent(QMouseEvent *event)
{
	emit clicked();
	QWidget::mousePressEvent(event);
}

void VideoView::mouseDoubleClickEvent(QMouseEvent *event)
{
	emit doubleClicked();
	QWidget::mouseDoubleClickEvent(event);
}

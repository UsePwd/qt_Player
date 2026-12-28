#include "TitleBar.h"

#include <QApplication>
#include <QEvent>
#include <QHBoxLayout>
#include <QLabel>
#include <QMouseEvent>
#include <QPushButton>
#include <QWindow>

TitleBar::TitleBar(QWidget *parent)
	: QWidget(parent)
{
	setObjectName(QStringLiteral("TitleBar"));
	setFixedHeight(42);

	m_icon = new QLabel(this);
	m_icon->setObjectName(QStringLiteral("AppIcon"));
	m_icon->setFixedSize(22, 22);
	m_icon->setScaledContents(true);
	m_icon->setPixmap(QApplication::windowIcon().pixmap(22, 22));

	m_title = new QLabel(this);
	m_title->setObjectName(QStringLiteral("AppName"));

	QPushButton *minimize = new QPushButton(QStringLiteral("—"), this);
	QPushButton *maximize = new QPushButton(this);
	QPushButton *close = new QPushButton(QChar(0x2715), this);
	m_maximizeButton = maximize;
	updateMaximizeButton();

	const QList<QPushButton *> buttons = { minimize, maximize, close };
	for (QPushButton *button : buttons)
	{
		button->setObjectName(QStringLiteral("WinBtn"));
		button->setFocusPolicy(Qt::NoFocus);
		button->setFixedSize(46, 42);
	}
	close->setObjectName(QStringLiteral("CloseBtn"));

	QHBoxLayout *layout = new QHBoxLayout(this);
	layout->setContentsMargins(14, 0, 0, 0);
	layout->setSpacing(0);
	layout->addWidget(m_icon);
	layout->addSpacing(8);
	layout->addWidget(m_title);
	layout->addStretch();
	layout->addWidget(minimize);
	layout->addWidget(maximize);
	layout->addWidget(close);

	// 双击子控件时也当作双击标题栏处理
	m_icon->installEventFilter(this);
	m_title->installEventFilter(this);

	connect(minimize, &QPushButton::clicked, this, &TitleBar::minimizeRequested);
	connect(maximize, &QPushButton::clicked, this, &TitleBar::maximizeRequested);
	connect(close, &QPushButton::clicked, this, &TitleBar::closeRequested);
}

void TitleBar::setWindowTitleText(const QString &text)
{
	m_title->setText(text);
}

void TitleBar::setWindowIconPixmap(const QPixmap &pixmap)
{
	m_icon->setPixmap(pixmap);
}

void TitleBar::setWindowMaximized(bool maximized)
{
	if (m_maximized == maximized)
		return;
	m_maximized = maximized;
	updateMaximizeButton();
}

void TitleBar::updateMaximizeButton()
{
	// 0x2610 空心方框表示最大化，0x2750 两个叠放的方框表示还原
	m_maximizeButton->setText(QString(QChar(m_maximized ? 0x2750 : 0x2610)));
	m_maximizeButton->setToolTip(m_maximized ? QStringLiteral("向下还原") : QStringLiteral("最大化"));
}

void TitleBar::mousePressEvent(QMouseEvent *event)
{
	if (event->button() == Qt::LeftButton && window()->windowHandle())
		window()->windowHandle()->startSystemMove();
	QWidget::mousePressEvent(event);
}

void TitleBar::mouseDoubleClickEvent(QMouseEvent *event)
{
	if (event->button() == Qt::LeftButton)
		emit maximizeRequested();
	QWidget::mouseDoubleClickEvent(event);
}

bool TitleBar::eventFilter(QObject *watched, QEvent *event)
{
	if (event->type() == QEvent::MouseButtonDblClick)
	{
		mouseDoubleClickEvent(static_cast<QMouseEvent *>(event));
		return true;
	}
	if (event->type() == QEvent::MouseButtonPress)
	{
		mousePressEvent(static_cast<QMouseEvent *>(event));
		return true;
	}
	return QWidget::eventFilter(watched, event);
}

#pragma once

#include <QWidget>

class QLabel;
class QPushButton;

/**
 * 自定义标题栏：按住可拖动窗口，双击切换最大化；右侧是最小化、最大化/还原、关闭按钮。
 */
class TitleBar : public QWidget
{
	Q_OBJECT

public:
	explicit TitleBar(QWidget *parent = nullptr);

	void setWindowTitleText(const QString &text);
	void setWindowIconPixmap(const QPixmap &pixmap);
	void setWindowMaximized(bool maximized);

signals:
	void minimizeRequested();
	void maximizeRequested();
	void closeRequested();

protected:
	void mousePressEvent(QMouseEvent *event) override;
	void mouseDoubleClickEvent(QMouseEvent *event) override;
	bool eventFilter(QObject *watched, QEvent *event) override;

private:
	void updateMaximizeButton();

	QLabel *m_icon = nullptr;
	QLabel *m_title = nullptr;
	QPushButton *m_maximizeButton = nullptr;
	bool m_maximized = false;
};

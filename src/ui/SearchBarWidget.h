#pragma once

#include <QWidget>
#include <QLineEdit>
#include <QLabel>
#include <QToolButton>

class SearchBarWidget : public QWidget {
    Q_OBJECT

public:
    explicit SearchBarWidget(QWidget *parent = nullptr);

    void activate();
    void deactivate();
    bool isActive() const;

    void updateMatchCount(int matchCount, int totalCount);

    QSize sizeHint() const override;
    QSize minimumSizeHint() const override;

signals:
    void searchChanged(const QString &query, bool isRegex);
    void searchSubmitted(const QString &text);   // Enter: the text may be a path to jump to
    void searchClosed();
    void locationTyped(const QString &text);   // the text turned out to be a path

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private slots:
    void onTextChanged(const QString &text);
    void onRegexToggled(bool checked);
    void onCloseClicked();

private:
    void refreshLook();
    QWidget *m_frame;
    QLabel *m_iconLabel;
    QLineEdit *m_lineEdit;
    QToolButton *m_regexBtn;
    QLabel *m_matchCountLabel;
    QToolButton *m_closeBtn;
};

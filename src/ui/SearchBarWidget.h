#pragma once

#include <QWidget>
#include <QLineEdit>
#include <QLabel>
#include <QToolButton>
#include "VfsTypes.h"

class QMenu;

class SearchBarWidget : public QWidget {
    Q_OBJECT

public:
    explicit SearchBarWidget(QWidget *parent = nullptr);

    void activate();
    void deactivate();
    void restore(const QString &text, bool isRegex, const SearchFilter &filter);     // shows a search that is already running
    bool isActive() const;

    void updateMatchCount(int matchCount, int totalCount);
    void setBusy(bool busy);                 // a search is still going through subfolders
    const SearchFilter& filter() const { return m_filter; }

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
    void buildFilterMenu();
    void clearFilter();
    void filterChanged();
    SearchFilter m_filter;
    bool m_busy = false;
    QString m_countText;
    QToolButton *m_filterBtn;
    QMenu *m_filterMenu;
    QWidget *m_frame;
    QLabel *m_iconLabel;
    QLineEdit *m_lineEdit;
    QToolButton *m_regexBtn;
    QLabel *m_matchCountLabel;
    QToolButton *m_closeBtn;
};

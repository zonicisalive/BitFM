#pragma once

#include <QWidget>
#include <QTabWidget>
#include <QTabBar>
#include "DirectoryViewTab.h"
#include "HeaderBar.h"

class CustomTabWidget : public QTabWidget {
public:
    using QTabWidget::QTabWidget;
    using QTabWidget::tabBar;
};

class PaneWidget : public QWidget {
    Q_OBJECT

public:
    explicit PaneWidget(const QString &initialPath = QString(), bool primary = false, QWidget *parent = nullptr);
    ~PaneWidget() override = default;

    DirectoryViewTab* currentTab() const;
    HeaderBar* headerBar() const { return m_header; }
    int tabCount() const;

    bool isActive() const;
    void setActive(bool active);
    void setHighlightEnabled(bool on);   // accent outline on the active pane (dual-pane only)

    QString currentPath() const;

public slots:
    DirectoryViewTab* addNewTab(const QString &path = QString());
    void closeCurrentTab();
    bool reopenClosedTab();          // brings back the most recently closed tab
    void nextTab();
    void previousTab();
    QStringList tabPaths() const;                              // for the next start
    int currentIndex() const { return m_tabWidget->currentIndex(); }
    void restoreTabs(const QStringList &paths, int current);   // replaces the tabs there are
    void navigateTo(const QString &path);
    void setSearchVisible(bool on);

signals:
    void paneActivated(PaneWidget *pane);
    void currentPathChanged(const QString &path);
    void statusMessageRequested(const QString &msg);
    void tabCountChanged(int count);
    void fileSelectionChanged(const QStringList &selectedPaths);
    void contentsLoaded();          // the tab on show was read again
    void zoomChanged(int newSize);
    void quickPreviewRequested();
    void searchVisibilityChanged(bool on);

protected:
    void mousePressEvent(QMouseEvent *event) override;
    void paintEvent(QPaintEvent *event) override;
    bool eventFilter(QObject *watched, QEvent *event) override;

private slots:
    void onTabCloseRequested(int index);
    void onCurrentTabChanged(int index);

private:
    QStringList m_closedTabs;   // paths of tabs closed in this pane, newest last

    void setupUi();
    void updateTabButtons();
    void connectTabSignals(DirectoryViewTab *tab);
    void syncHeaderToTab(DirectoryViewTab *tab);

    HeaderBar *m_header = nullptr;
    CustomTabWidget *m_tabWidget = nullptr;
    bool m_isActive = false;
    bool m_primary = false;
    bool m_highlight = false;
};

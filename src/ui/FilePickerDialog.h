#pragma once

#include <QDialog>
#include <QLineEdit>
#include <QComboBox>
#include <QPushButton>
#include <QLabel>
#include <QSplitter>
#include <QToolBar>
#include <QAction>
#include <QStack>
#include <QTimer>
#include "FileSystemModel.h"
#include "FileFilterProxyModel.h"
#include "FileViewWidget.h"
#include "BreadcrumbBar.h"
#include "SidebarWidget.h"
#include "SearchBarWidget.h"

enum class PickerMode {
    SaveFile,
    OpenFile,
    ChooseFolder
};

class FilePickerDialog : public QDialog {
    Q_OBJECT

public:
    explicit FilePickerDialog(PickerMode mode, const QString &initialPath = QString(),
                              const QString &defaultName = QString(), QWidget *parent = nullptr);

    QString selectedPath() const;
    QStringList selectedPaths() const;
    void setMultipleSelection(bool multiple);
    bool isMultipleSelection() const;
    void setFilter(const QString &filter);
    // Replaces the built-in filter list with the ones the calling application asked for.
    void setNameFilters(const QList<QPair<QString, QStringList>> &filters, int currentIndex = 0);
    int currentNameFilter() const;                                  // index into those, or -1
    void setAcceptLabel(const QString &label);
    // An extra question the calling application wants answered: a list, or without options a check box.
    void addChoice(const QString &id, const QString &label, const QList<QPair<QString, QString>> &options, const QString &initial);
    QList<QPair<QString, QString>> choices() const;                 // id and answer, in the order they were added
    void cancel();                                                  // closes it along with any question it has open

public slots:
    bool navigateTo(const QString &path, bool recordHistory = true);
    void navigateBack();
    void navigateForward();
    void navigateUp();
    void navigateHome();
    void toggleSearch();
    void toggleHiddenFiles();
    void toggleViewMode();
    void createNewFolder();

protected:
    void paintEvent(QPaintEvent *event) override;

private slots:
    void onFileSelectionChanged(const QStringList &selectedPaths);
    void onActionAccept();
    void onSearchChanged(const QString &pattern, bool isRegex);
    void onFilterChanged(int matching, int total);
    void onDirectoryLoaded(const QString &path, int itemCount);

private:
    void setupUi();
    void closeSearch();
    void editLocation(const QString &prefix);
    void goToLocation(const QString &path);
    void showLocationError(const QString &message);
    void setAutoName(const QStringList &paths);
    bool nameIsAuto() const;
    QString baseDir() const;
    void finish(const QStringList &paths);
    void updateNavButtons();

    PickerMode m_mode;
    bool m_multiple = false;
    QString m_initialPath;
    QString m_defaultName;
    QStringList m_resultPaths;
    QString m_autoName;        // last text the dialog itself put in the name field
    QStringList m_autoPaths;   // and the items it stands for

    QStack<QString> m_backStack;
    QStack<QString> m_forwardStack;

    FileSystemModel *m_fileModel = nullptr;
    FileFilterProxyModel *m_proxyModel = nullptr;
    FileViewWidget *m_fileView = nullptr;
    BreadcrumbBar *m_breadcrumbBar = nullptr;
    SidebarWidget *m_sidebar = nullptr;
    SearchBarWidget *m_searchBar = nullptr;

    class HeaderBar *m_header = nullptr;
    QAction *m_actBack = nullptr;
    QAction *m_actForward = nullptr;
    QAction *m_actUp = nullptr;
    QAction *m_actHome = nullptr;
    QAction *m_actSearch = nullptr;
    QAction *m_actNewFolder = nullptr;
    QAction *m_actToggleHidden = nullptr;
    QAction *m_actToggleViewMode = nullptr;

    QLineEdit *m_fileNameEdit = nullptr;
    QComboBox *m_filterCombo = nullptr;
    QPushButton *m_acceptBtn = nullptr;
    class QGridLayout *m_choiceRow = nullptr;
    QList<QPair<QString, QWidget*>> m_choices;
    bool m_ownFilters = false;
    QPushButton *m_cancelBtn = nullptr;

    QTimer m_searchDebounceTimer;
    QString m_lastSearchPattern;
    bool m_lastSearchRegex = false;
};

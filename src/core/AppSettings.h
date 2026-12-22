#pragma once

#include <QObject>
#include <QSettings>
#include <QString>
#include <QByteArray>
#include <QList>
#include <QStringList>
#include <Qt>

class AppSettings : public QObject {
    Q_OBJECT

public:
    static AppSettings& instance();
    void reload();      // picks up what another BitFM process has changed since

    // View mode (0 = DetailedList, 1 = IconGrid)
    int viewMode() const;
    void setViewMode(int mode);

    // Show hidden files
    bool showHiddenFiles() const;
    void setShowHiddenFiles(bool show);

    // Zoom level / icon size
    int zoomLevel() const;
    void setZoomLevel(int level);

    // Sorting state
    // Per-folder view memory: mode + sort as the user left that folder.
    struct FolderView { int mode = -1; int sortColumn = 0; Qt::SortOrder sortOrder = Qt::AscendingOrder;
                        bool isValid() const { return mode >= 0; } };
    FolderView folderView(const QString &path) const;
    void rememberFolderView(const QString &path, const FolderView &view);

    bool foldersFirst() const;
    void setFoldersFirst(bool on);

    int sortColumn() const;
    void setSortColumn(int col);

    Qt::SortOrder sortOrder() const;
    void setSortOrder(Qt::SortOrder order);

    // Header column layout state (widths, positions)
    QByteArray headerState() const;
    void setHeaderState(const QByteArray &state);

    // Last opened directory
    QString lastDirectory() const;
    void setLastDirectory(const QString &path);

    // Window layout & geometry
    QByteArray windowGeometry() const;
    void setWindowGeometry(const QByteArray &geometry);

    QByteArray windowState() const;
    void setWindowState(const QByteArray &state);

    QList<int> mainSplitterSizes() const;
    void setMainSplitterSizes(const QList<int> &sizes);

    QList<int> panesSplitterSizes() const;
    void setPanesSplitterSizes(const QList<int> &sizes);

    bool isDualPaneEnabled() const;
    void setDualPaneEnabled(bool enabled);

    bool isInspectorVisible() const;
    void setInspectorVisible(bool visible);

    // Window translucency & opacity
    bool isTranslucencyEnabled() const;
    void setTranslucencyEnabled(bool enabled);

    double windowOpacity() const;
    void setWindowOpacity(double opacity);

    // Design tokens (Preferences → Appearance)
    int cornerRadius() const;            // 0..16 px
    void setCornerRadius(int px);
    int density() const;                 // 0 compact, 1 normal, 2 spacious
    void setDensity(int d);
    QString fontFamily() const;          // empty = system default
    void setFontFamily(const QString &family);
    int fontSize() const;                // 0 = default (13)
    void setFontSize(int pt);
    double dialogOpacity() const;        // 0.5..1.0, alpha of dialog cards (default opaque)
    void setDialogOpacity(double alpha);
    double paneOpacity() const;          // 0.3..1.0, fill alpha of the file pane card when translucent
    void setPaneOpacity(double alpha);
    QString iconTheme() const;           // empty = auto
    void setIconTheme(const QString &name);

    // Layout (Preferences → Layout)
    int sidebarSide() const;             // 0 left, 1 right, 2 hidden
    void setSidebarSide(int side);
    int inspectorSide() const;           // 0 right, 1 left
    void setInspectorSide(int side);
    bool isMenubarVisible() const;
    void setMenubarVisible(bool visible);
    bool isStatusbarVisible() const;
    void setStatusbarVisible(bool visible);
    int drawerHeight() const;
    void setDrawerHeight(int px);

    // Plain on/off and text preferences that need no code of their own.
    bool option(const QString &key, bool fallback) const;
    void setOption(const QString &key, bool on);
    QString language() const;            // empty = the system's
    void setLanguage(const QString &code);
    int groupBy() const;                 // 0 none, 1 type, 2 date
    void setGroupBy(int mode);

    // Header bar toolbar composition (ordered action ids, "-" = separator)
    QStringList toolbarItems() const;
    void setToolbarItems(const QStringList &ids);
    static QStringList defaultToolbarItems();

signals:
    void appearanceTokensChanged();
    void layoutChanged();
    void toolbarItemsChanged();
    void optionChanged(const QString &key, bool on);
    void groupByChanged(int mode);
    void viewModeChanged(int mode);
    void showHiddenFilesChanged(bool show);
    void zoomLevelChanged(int level);
    void sortingChanged(int col, Qt::SortOrder order);
    void translucencyChanged(bool enabled);
    void windowOpacityChanged(double opacity);

private:
    void load();
    AppSettings();
    ~AppSettings() override = default;

    int m_viewMode = 0;
    bool m_showHidden = false;
    int m_zoomLevel = 56;
    mutable QVariantMap m_folderViews;   // path -> "mode,col,order"
    mutable bool m_folderViewsLoaded = false;
    int m_sortColumn = 0;
    Qt::SortOrder m_sortOrder = Qt::AscendingOrder;
    QString m_lastDir;
};

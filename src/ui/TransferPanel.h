#pragma once

#include <QHash>
#include <QTimer>
#include <QWidget>
#include "FileJob.h"

class QLabel;
class QProgressBar;
class QToolButton;
class QVBoxLayout;

// The running and waiting file operations, one row each, with pause and cancel. Hidden while
// nothing is going on; quick operations finish before their row would appear.
class TransferPanel : public QWidget {
    Q_OBJECT

public:
    explicit TransferPanel(QWidget *parent = nullptr);

protected:
    void paintEvent(QPaintEvent *event) override;

private:
    struct Row {
        QWidget *widget = nullptr;
        QLabel *title = nullptr, *detail = nullptr;
        QProgressBar *bar = nullptr;
        QToolButton *pause = nullptr;
        QElapsedTimer age, sample;
        qint64 lastBytes = 0;
        double speed = 0;          // bytes per second, smoothed
    };
    void add(FileJob *job);
    void remove(FileJob *job);
    void update(FileJob *job, Row &row);
    void refresh();

    QHash<FileJob*, Row> m_rows;
    QVBoxLayout *m_layout;
    QTimer m_timer;
};

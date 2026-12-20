#include "TransferPanel.h"
#include "ThemeManager.h"
#include "VfsTypes.h"
#include <QHBoxLayout>
#include <QLabel>
#include <QPainter>
#include <QProgressBar>
#include <QToolButton>
#include <QVBoxLayout>

TransferPanel::TransferPanel(QWidget *parent) : QWidget(parent) {
    setObjectName("TransferPanel");
    setAccessibleName(tr("File operations"));
    m_layout = new QVBoxLayout(this);
    m_layout->setContentsMargins(14, 8, 10, 8);
    m_layout->setSpacing(6);
    hide();

    m_timer.setInterval(200);
    connect(&m_timer, &QTimer::timeout, this, &TransferPanel::refresh);
    JobQueue &queue = JobQueue::instance();
    connect(&queue, &JobQueue::jobAdded, this, &TransferPanel::add);
    connect(&queue, &JobQueue::jobFinished, this, &TransferPanel::remove);
    for (FileJob *job : queue.jobs()) add(job);
}

void TransferPanel::paintEvent(QPaintEvent *) {
    QPainter p(this);
    ThemeManager::paintCard(p, rect());
}

void TransferPanel::add(FileJob *job) {
    Row row;
    row.widget = new QWidget(this);
    auto *line = new QHBoxLayout(row.widget);
    line->setContentsMargins(0, 0, 0, 0);
    line->setSpacing(10);

    auto *text = new QVBoxLayout;
    text->setSpacing(3);
    row.title = new QLabel(job->title(), row.widget);
    row.title->setStyleSheet(ThemeManager::css(QString("color: %1; font-size: 12px; font-weight: 600; background: transparent;").arg(ThemeManager::TEXT_PRIMARY)));
    row.detail = new QLabel(row.widget);
    row.detail->setTextFormat(Qt::PlainText);
    row.detail->setMinimumWidth(1);            // long names must not widen the window
    row.detail->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    row.detail->setStyleSheet(ThemeManager::css(QString("color: %1; font-size: 11px; background: transparent;").arg(ThemeManager::TEXT_SECONDARY)));
    auto *top = new QHBoxLayout;
    top->setSpacing(10);
    top->addWidget(row.title);
    top->addWidget(row.detail, 1);
    text->addLayout(top);
    row.bar = new QProgressBar(row.widget);
    row.bar->setTextVisible(false);
    row.bar->setFixedHeight(6);
    row.bar->setAccessibleName(job->title());
    row.bar->setStyleSheet(ThemeManager::css(QString(
        "QProgressBar { border: none; border-radius: 3px /*fixed*/; background: %1; }"
        "QProgressBar::chunk { background: %2; border-radius: 3px /*fixed*/; }").arg(ThemeManager::BG_OVERLAY, ThemeManager::ACCENT)));
    text->addWidget(row.bar);
    line->addLayout(text, 1);

    auto button = [&](const char *icon, const char *fallback, const QString &tip) {
        auto *b = new QToolButton(row.widget);
        b->setAutoRaise(true);
        b->setIcon(ThemeManager::tintedIcon(icon, fallback, QColor(ThemeManager::TEXT_SECONDARY), 16));
        b->setToolTip(tip);
        b->setAccessibleName(tip);
        line->addWidget(b);
        return b;
    };
    row.pause = button("media-playback-pause", "player_pause", tr("Pause"));
    connect(row.pause, &QToolButton::clicked, job, [job]() { job->setPaused(!job->isPaused()); });
    QToolButton *cancel = button("window-close", "dialog-close", tr("Cancel"));
    connect(cancel, &QToolButton::clicked, job, [job, cancel]() { cancel->setEnabled(false); job->cancel(); });
    connect(job, &FileJob::pausedChanged, row.pause, [pause = row.pause](bool paused) {
        pause->setIcon(ThemeManager::tintedIcon(paused ? "media-playback-start" : "media-playback-pause", "player_play", QColor(ThemeManager::TEXT_SECONDARY), 16));
        pause->setToolTip(paused ? tr("Resume") : tr("Pause"));
        pause->setAccessibleName(pause->toolTip());
    });

    row.widget->hide();
    row.age.start();
    row.sample.start();
    m_layout->addWidget(row.widget);
    m_rows.insert(job, row);
    m_timer.start();
}

void TransferPanel::remove(FileJob *job) {
    const Row row = m_rows.take(job);
    if (row.widget) { row.widget->hide(); row.widget->deleteLater(); }
    if (m_rows.isEmpty()) { m_timer.stop(); hide(); }
}

void TransferPanel::refresh() {
    bool any = false;
    for (auto it = m_rows.begin(); it != m_rows.end(); ++it) {
        if (it->age.elapsed() < 400) continue;
        update(it.key(), *it);
        it->widget->show();
        any = true;
    }
    setVisible(any);
}

void TransferPanel::update(FileJob *job, Row &row) {
    const JobProgress p = job->progress();
    if (const qint64 ms = row.sample.elapsed(); ms >= 1000 && !job->isPaused()) {
        const double now = (p.bytes - row.lastBytes) * 1000.0 / ms;
        row.speed = row.speed > 0 ? row.speed * 0.7 + qMax(0.0, now) * 0.3 : qMax(0.0, now);
        row.lastBytes = p.bytes;
        row.sample.restart();
    }

    int percent = p.percent;
    if (percent < 0 && p.totalBytes > 0) percent = int(qMin<qint64>(100, p.bytes * 100 / p.totalBytes));
    else if (percent < 0 && p.totalItems > 0) percent = qMin(100, p.items * 100 / p.totalItems);
    const bool unknown = !p.stage.isEmpty() || percent < 0;
    row.bar->setRange(0, unknown && job->isRunning() && !job->isPaused() ? 0 : 100);
    if (!unknown) row.bar->setValue(percent);

    QStringList parts;
    if (job->isPaused()) parts << tr("Paused");
    else if (!job->isRunning()) parts << tr("Waiting");
    if (!p.stage.isEmpty()) parts << p.stage;
    else {
        if (p.totalBytes > 0) parts << tr("%1 of %2").arg(FileItem::formatFileSize(p.bytes), FileItem::formatFileSize(p.totalBytes));
        else if (percent >= 0) parts << QString("%1%").arg(percent);
        if (row.speed > 1024 && !job->isPaused() && p.totalBytes > 0) {
            parts << tr("%1/s").arg(FileItem::formatFileSize(qint64(row.speed)));
            const qint64 left = qint64((p.totalBytes - p.bytes) / row.speed);
            if (left > 0) parts << (left < 60 ? tr("%n second(s) left", "", int(left)) : left < 5400 ? tr("%n minute(s) left", "", int((left + 59) / 60))
                                                                                          : tr("%n hour(s) left", "", int((left + 1800) / 3600)));
        }
        if (!p.item.isEmpty()) parts << p.item.section('/', -1);
    }
    row.detail->setText(parts.join("  ·  "));
}

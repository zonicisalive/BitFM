#include "ConflictResolutionDialog.h"
#include "ThemeManager.h"
#include "VfsTypes.h"
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QGridLayout>
#include <QGroupBox>
#include <QLabel>
#include <QFileInfo>
#include <QIcon>
#include <QMimeDatabase>

ConflictResolutionDialog::ConflictResolutionDialog(const QString &sourcePath, const QString &destinationPath, QWidget *parent)
    : CardDialog(parent)
{
    setWindowTitle(tr("File Conflict"));
    setModal(true);
    setContentsMargins(10, 10, 10, 10);

    setupUi(sourcePath, destinationPath);
    resize(sizeHint().expandedTo(QSize(560, 320)));
}

void ConflictResolutionDialog::setupUi(const QString &sourcePath, const QString &destinationPath) {
    QVBoxLayout *mainLayout = new QVBoxLayout(this);
    mainLayout->setSpacing(14);

    QLabel *headerLabel = new QLabel(
        tr("<b>A file with the same name already exists in this location.</b><br>"
           "What would you like to do?"),
        this
    );
    headerLabel->setTextFormat(Qt::RichText);
    mainLayout->addWidget(headerLabel);

    QHBoxLayout *cardsLayout = new QHBoxLayout();
    cardsLayout->setSpacing(12);

    QMimeDatabase mimeDb;

    // 1. Existing File Card
    QFileInfo destInfo(destinationPath);
    QGroupBox *destBox = new QGroupBox(tr("Existing File"), this);
    QVBoxLayout *destLayout = new QVBoxLayout(destBox);
    QLabel *destIcon = new QLabel(destBox);
    destIcon->setPixmap(QIcon::fromTheme(mimeDb.mimeTypeForFile(destInfo).iconName(), QIcon::fromTheme("text-x-generic")).pixmap(32, 32));
    destLayout->addWidget(destIcon, 0, Qt::AlignCenter);
    QLabel *destName = new QLabel(QString("<b>%1</b>").arg(destInfo.fileName().toHtmlEscaped()), destBox);
    destName->setTextFormat(Qt::RichText);
    destName->setAlignment(Qt::AlignCenter);
    destLayout->addWidget(destName);
    QLabel *destDetails = new QLabel(
        QString("Size: %1<br>Modified: %2")
        .arg(FileItem::formatFileSize(destInfo.size()))
        .arg(destInfo.lastModified().toString("yyyy-MM-dd hh:mm")),
        destBox
    );
    destDetails->setTextFormat(Qt::RichText);
    destDetails->setAlignment(Qt::AlignCenter);
    destLayout->addWidget(destDetails);
    cardsLayout->addWidget(destBox);

    // 2. New / Source File Card
    QFileInfo srcInfo(sourcePath);
    QGroupBox *srcBox = new QGroupBox(tr("New File (Source)"), this);
    QVBoxLayout *srcLayout = new QVBoxLayout(srcBox);
    QLabel *srcIcon = new QLabel(srcBox);
    srcIcon->setPixmap(QIcon::fromTheme(mimeDb.mimeTypeForFile(srcInfo).iconName(), QIcon::fromTheme("text-x-generic")).pixmap(32, 32));
    srcLayout->addWidget(srcIcon, 0, Qt::AlignCenter);
    QLabel *srcName = new QLabel(QString("<b>%1</b>").arg(srcInfo.fileName().toHtmlEscaped()), srcBox);
    srcName->setTextFormat(Qt::RichText);
    srcName->setAlignment(Qt::AlignCenter);
    srcLayout->addWidget(srcName);
    QLabel *srcDetails = new QLabel(
        QString("Size: %1<br>Modified: %2")
        .arg(FileItem::formatFileSize(srcInfo.size()))
        .arg(srcInfo.lastModified().toString("yyyy-MM-dd hh:mm")),
        srcBox
    );
    srcDetails->setTextFormat(Qt::RichText);
    srcDetails->setAlignment(Qt::AlignCenter);
    srcLayout->addWidget(srcDetails);
    cardsLayout->addWidget(srcBox);

    mainLayout->addLayout(cardsLayout);

    m_applyToAllCheckBox = new QCheckBox(tr("Apply this choice to all remaining conflicts"), this);
    mainLayout->addWidget(m_applyToAllCheckBox);

    // Buttons
    QHBoxLayout *buttonsLayout = new QHBoxLayout();
    buttonsLayout->setSpacing(8);
    buttonsLayout->addStretch();

    QPushButton *renameBtn = new QPushButton(tr("Keep Both (Auto-Rename)"), this);
    connect(renameBtn, &QPushButton::clicked, this, &ConflictResolutionDialog::onRenameClicked);
    renameBtn->setDefault(true);     // the choice that loses nothing

    QPushButton *skipBtn = new QPushButton(tr("Skip"), this);
    connect(skipBtn, &QPushButton::clicked, this, &ConflictResolutionDialog::onSkipClicked);

    QPushButton *overwriteBtn = new QPushButton(tr("Overwrite"), this);
    connect(overwriteBtn, &QPushButton::clicked, this, &ConflictResolutionDialog::onOverwriteClicked);

    QPushButton *cancelBtn = new QPushButton(tr("Cancel"), this);
    connect(cancelBtn, &QPushButton::clicked, this, &ConflictResolutionDialog::onCancelClicked);
    for (QPushButton *b : { cancelBtn, skipBtn, overwriteBtn, renameBtn }) buttonsLayout->addWidget(b);

    mainLayout->addLayout(buttonsLayout);
}

ConflictAction ConflictResolutionDialog::selectedAction() const {
    return m_selectedAction;
}

bool ConflictResolutionDialog::applyToAll() const {
    return m_applyToAllCheckBox && m_applyToAllCheckBox->isChecked();
}

void ConflictResolutionDialog::onOverwriteClicked() {
    m_selectedAction = ConflictAction::Overwrite;
    accept();
}

void ConflictResolutionDialog::onSkipClicked() {
    m_selectedAction = ConflictAction::Skip;
    accept();
}

void ConflictResolutionDialog::onRenameClicked() {
    m_selectedAction = ConflictAction::Rename;
    accept();
}

void ConflictResolutionDialog::onCancelClicked() {
    m_selectedAction = ConflictAction::Cancel;
    reject();
}

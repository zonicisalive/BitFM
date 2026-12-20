#include "Translation.h"
#include "AppSettings.h"
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QHash>
#include <QLibraryInfo>
#include <QLocale>
#include <QStandardPaths>
#include <QTranslator>
#include <QXmlStreamReader>

namespace {

class TsTranslator : public QTranslator {
public:
    using QTranslator::QTranslator;

    bool readFile(const QString &path) {
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly)) return false;
        QXmlStreamReader xml(&file);
        QString context, source;
        while (!xml.atEnd()) {
            if (xml.readNext() != QXmlStreamReader::StartElement) continue;
            if (xml.name() == u"name") context = xml.readElementText();
            else if (xml.name() == u"source") source = xml.readElementText();
            else if (xml.name() == u"translation") {
                QStringList forms;
                QString text;
                while (!(xml.readNext() == QXmlStreamReader::EndElement && xml.name() == u"translation") && !xml.atEnd()) {
                    if (xml.isStartElement() && xml.name() == u"numerusform") forms << xml.readElementText();
                    else if (xml.isCharacters()) text += xml.text();
                }
                if (forms.isEmpty()) forms << text;
                if (source.isEmpty() || forms.first().isEmpty()) continue;
                m_byContext.insert(context + '\x04' + source, forms);
                if (!m_any.contains(source)) m_any.insert(source, forms);
            }
        }
        return !m_any.isEmpty();
    }

    QString translate(const char *context, const char *source, const char *, int n) const override {
        const QString text = QString::fromUtf8(source);
        auto it = m_byContext.constFind(QString::fromUtf8(context) + '\x04' + text);
        if (it == m_byContext.cend()) {
            it = m_any.constFind(text);     // the same words mean the same thing across this app
            if (it == m_any.cend()) return {};
        }
        // ponytail: one/many covers the languages shipped; Slavic or Arabic plurals need real rules here.
        return it->value(n < 0 || n == 1 ? 0 : it->size() - 1);
    }
    bool isEmpty() const override { return m_any.isEmpty(); }

private:
    QHash<QString, QStringList> m_byContext, m_any;
};

QStringList folders() {
    return { QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation) + "/bitfm/translations", ":/translations" };
}

}

void Translation::install(QCoreApplication &app) {
    QString code = AppSettings::instance().language();
    if (code.isEmpty()) code = QLocale::system().name();     // "es_MX"
    if (code.startsWith("en") || code == "C") return;

    auto *qt = new QTranslator(&app);                        // Yes, No, Cancel in Qt's own dialogs
    if (qt->load("qtbase_" + code, QLibraryInfo::path(QLibraryInfo::TranslationsPath))) app.installTranslator(qt);

    for (const QString &name : { code, code.section('_', 0, 0) }) {
        for (const QString &folder : folders()) {
            auto *ts = new TsTranslator(&app);
            if (ts->readFile(folder + "/bitfm_" + name + ".ts")) { app.installTranslator(ts); return; }
            delete ts;
        }
    }
}

QList<QPair<QString, QString>> Translation::available() {
    QList<QPair<QString, QString>> out { { "en", "English" } };
    for (const QString &folder : folders()) {
        for (const QString &file : QDir(folder).entryList({ "bitfm_*.ts" }, QDir::Files, QDir::Name)) {
            const QString code = file.mid(6).chopped(3);
            QString name = QLocale(code).nativeLanguageName();
            if (!name.isEmpty()) name[0] = name[0].toUpper();
            const QPair<QString, QString> entry { code, name.isEmpty() ? code : name };
            if (!out.contains(entry)) out << entry;
        }
    }
    return out;
}

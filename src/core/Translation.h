#pragma once

#include <QList>
#include <QPair>
#include <QString>

class QCoreApplication;

// Translations are plain Qt Linguist .ts files, read as they are: no build step, and dropping
// "bitfm_<language>.ts" into ~/.local/share/bitfm/translations adds or overrides a language.
namespace Translation {
void install(QCoreApplication &app);
QList<QPair<QString, QString>> available();   // language code, native name
}

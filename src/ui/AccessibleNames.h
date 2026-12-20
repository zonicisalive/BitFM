#pragma once

#include <QAbstractButton>
#include <QEvent>
#include <QLineEdit>
#include <QRegularExpression>

// Icon-only buttons and bare text fields say nothing to a screen reader. Their tooltip or
// placeholder already describes them, so use it as the name, for every window in the app.
class AccessibleNames : public QObject {
public:
    using QObject::QObject;
    bool eventFilter(QObject *watched, QEvent *event) override {
        if ((event->type() != QEvent::Show && event->type() != QEvent::ToolTipChange) || !watched->isWidgetType()) return false;
        auto *w = static_cast<QWidget*>(watched);
        const QString given = w->property("autoAccessibleName").toString();
        if (!w->accessibleName().isEmpty() && w->accessibleName() != given) return false;      // named by hand
        QString name;
        if (auto *button = qobject_cast<QAbstractButton*>(w); button && button->text().isEmpty()) {
            static const QRegularExpression tags("<[^>]*>");
            name = button->toolTip().remove(tags);
        } else if (auto *edit = qobject_cast<QLineEdit*>(w)) {
            name = edit->placeholderText();
        }
        if (!name.isEmpty() && name != given) {
            w->setProperty("autoAccessibleName", name);
            w->setAccessibleName(name);
        }
        return false;
    }
};

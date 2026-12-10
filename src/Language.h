#pragma once

#include <QObject>
#include <QTranslator>

#include <utility>

class Language : public QObject {
    Q_OBJECT
public:
    Language();
    bool isFrench() const { return m_french; }
    void setFrench(bool french);

    // Set widget text now and refresh it when the user switches languages.
    template<typename Update>
    void onChange(QObject *widget, Update update)
    {
        update();
        connect(this, &Language::changed, widget, std::move(update));
    }

signals:
    void changed();

private:
    void apply();
    bool m_french;
    QTranslator m_appTranslator;
    QTranslator m_qtTranslator;
};

#include "Language.h"

#include <QCoreApplication>
#include <QLibraryInfo>
#include <QSettings>

Language::Language() : m_french(QSettings().value("language", "en").toString() == "fr")
{
    if (!m_appTranslator.load(":/i18n/insv360_fr.qm"))
        qWarning("Could not load the bundled French translation");
    const auto qtDirectory = QLibraryInfo::path(QLibraryInfo::TranslationsPath);
    // Qt supplies the translations for its own dialogs and command-line help.
    (void)m_qtTranslator.load("qtbase_fr", qtDirectory);
    apply();
}

void Language::setFrench(bool french)
{
    if (french == m_french) return;
    m_french = french;
    apply();
    QSettings().setValue("language", french ? "fr" : "en");
    emit changed();
}

void Language::apply()
{
    if (m_french) {
        QCoreApplication::installTranslator(&m_qtTranslator);
        QCoreApplication::installTranslator(&m_appTranslator);
    } else {
        QCoreApplication::removeTranslator(&m_appTranslator);
        QCoreApplication::removeTranslator(&m_qtTranslator);
    }
}

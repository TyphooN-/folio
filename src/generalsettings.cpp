#include "generalsettings.h"

#include "pathwatch.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QQmlEngine>
#include <QSettings>
#include <QVariant>

namespace {

// Top-level keys, like the last-used viewMode. QSettings writes a group named
// "general" as [%General], which a new process reads back as "General/".
const auto startFolderKey = QStringLiteral("startFolder");
const auto newWindowViewKey = QStringLiteral("newWindowView");
const auto fileThumbnailsKey = QStringLiteral("fileThumbnails");

QString viewChoice(const QString &view) {
    return view == "columns" || view == "list" || view == "grid" ? view : QStringLiteral("last");
}

bool savePreference(const QString &key, const QVariant &value) {
    QSettings settings;
    settings.setValue(key, value);
    settings.sync();
    return settings.status() == QSettings::NoError;
}

bool isFolder(const QString &path) {
    if (!QDir::isAbsolutePath(path) || path.startsWith(':'))
        return false;
    const QFileInfo info(path);
    return info.isDir() && info.isReadable() && info.isExecutable();
}

} // namespace

GeneralSettings::GeneralSettings(QObject *parent) : QObject(parent) {
    m_debounce.setSingleShot(true);
    m_debounce.setInterval(80);
    connect(&m_watcher, &QFileSystemWatcher::directoryChanged, this, [this] { m_debounce.start(); });
    connect(&m_watcher, &QFileSystemWatcher::fileChanged, this, [this] { m_debounce.start(); });
    connect(&m_debounce, &QTimer::timeout, this, &GeneralSettings::reload);
    reload();
}

GeneralSettings &GeneralSettings::instance() {
    static auto *const settings = new GeneralSettings(QCoreApplication::instance());
    return *settings;
}

void GeneralSettings::registerQml() {
    qmlRegisterSingletonType<GeneralSettings>("Folio", 1, 0, "GeneralSettings", [](QQmlEngine *, QJSEngine *) -> QObject * {
        auto *settings = &instance();
        QQmlEngine::setObjectOwnership(settings, QQmlEngine::CppOwnership);
        return settings;
    });
}

void GeneralSettings::reload() {
    // A fresh QSettings rereads folio.conf if another process changed it.
    QSettings settings;
    // Saving replaces folio.conf, so watch its folder too and re-arm after
    // every change.
    armPathWatch(m_watcher, {settings.fileName()}, true);
    const QString startFolder = settings.value(startFolderKey).toString();
    const QString view = viewChoice(settings.value(newWindowViewKey).toString());
    const bool thumbnails = settings.value(fileThumbnailsKey, true).toBool();
    if (startFolder != m_startFolder) {
        m_startFolder = startFolder;
        emit startFolderChanged();
    }
    if (view != m_newWindowView) {
        m_newWindowView = view;
        emit newWindowViewChanged();
    }
    if (thumbnails != m_fileThumbnails) {
        m_fileThumbnails = thumbnails;
        emit fileThumbnailsChanged();
    }
}

QString GeneralSettings::startupFolder() {
    const QString folder = QSettings().value(startFolderKey).toString();
    return isFolder(folder) ? folder : QDir::homePath();
}

QString GeneralSettings::setStartFolder(const QString &path) {
    QString folder = path;
    if (folder == "~" || folder.startsWith("~/"))
        folder.replace(0, 1, QDir::homePath());
    if (!folder.isEmpty()) {
        folder = QDir::cleanPath(folder);
        if (!isFolder(folder))
            return tr("Enter the path of an existing, readable folder.");
        if (folder == QDir::homePath())
            folder.clear();
    }
    if (folder == m_startFolder)
        return {};
    if (!savePreference(startFolderKey, folder))
        return tr("Couldn't save General settings.");
    m_startFolder = folder;
    emit startFolderChanged();
    return {};
}

QString GeneralSettings::setNewWindowView(const QString &view) {
    const QString choice = viewChoice(view);
    if (choice == m_newWindowView)
        return {};
    if (!savePreference(newWindowViewKey, choice))
        return tr("Couldn't save General settings.");
    m_newWindowView = choice;
    emit newWindowViewChanged();
    return {};
}

QString GeneralSettings::setFileThumbnails(bool enabled) {
    if (enabled == m_fileThumbnails)
        return {};
    if (!savePreference(fileThumbnailsKey, enabled))
        return tr("Couldn't save General settings.");
    m_fileThumbnails = enabled;
    emit fileThumbnailsChanged();
    return {};
}

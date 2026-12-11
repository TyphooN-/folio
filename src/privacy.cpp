#include "privacy.h"
#include "foldermodel.h"
#include "notifications.h"
#include "pathwatch.h"

#include <QCoreApplication>
#include <QDir>
#include <QEventLoopLocker>
#include <QFile>
#include <QFutureWatcher>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLockFile>
#include <QQmlEngine>
#include <QSaveFile>
#include <QStandardPaths>
#include <QtConcurrent/QtConcurrentRun>
#include <atomic>
#include <cerrno>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <sys/stat.h>
#include <unistd.h>

#undef signals
#include <gio/gio.h>
#define G_SETTINGS_ENABLE_BACKEND
#include <gio/gsettingsbackend.h>
#undef G_SETTINGS_ENABLE_BACKEND
#define signals Q_SIGNALS

namespace {
constexpr auto desktopSchema = "org.gnome.desktop.privacy";
constexpr auto desktopPath = "/org/gnome/desktop/privacy/";
constexpr auto desktopKey = "remember-recent-files";
constexpr qint64 optionsSizeLimit = 8192;

// A changed revision invalidates work that was queued or decoding. Once
// denied, an exclusive try-lock confirms that no operation admitted under
// the previous revision can still be opening or publishing a file. The
// UI never waits on that lock: XDG directories can live on a slow mount.
struct DiskGate {
    std::atomic<quint64> revision{1};
    std::shared_mutex active;

    bool request(bool allow) {
        if ((revision.load() % 2 == 0) == allow)
            return false;
        ++revision;
        return true;
    }
    bool use(quint64 expected, const std::function<bool()> &io) {
        if (expected % 2 != 0 || expected != revision.load())
            return false;
        const std::shared_lock lock(active);
        return expected == revision.load() && io();
    }
    bool finishing() {
        if (revision.load() % 2 == 0)
            return false;
        const std::unique_lock lock(active, std::try_to_lock);
        return !lock.owns_lock();
    }
};
// Listing workers can outlive the UI at shutdown, e.g. a stalled mount.
DiskGate &recentsGate() {
    static auto *const gate = new DiskGate;
    return *gate;
}

DiskGate &thumbnailGate() {
    static auto *const gate = new DiskGate;
    return *gate;
}

// An absent file is a new profile. An unreadable or malformed file is not:
// never make a failed read turn history, caches or plugins back on.
std::optional<QJsonObject> savedOptions(const QString &path) {
    const QByteArray name = QFile::encodeName(path);
    const int fd = ::open(name.constData(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) {
        struct stat entry{};
        if (errno == ENOENT && ::lstat(name.constData(), &entry) < 0 && errno == ENOENT)
            return QJsonObject{};
        return {};
    }
    QFile file;
    if (!file.open(fd, QIODevice::ReadOnly, QFileDevice::AutoCloseHandle)) {
        ::close(fd);
        return {};
    }
    struct stat info{};
    if (::fstat(fd, &info) != 0 || !S_ISREG(info.st_mode))
        return {};
    const QByteArray bytes = file.read(optionsSizeLimit + 1);
    if (file.error() != QFileDevice::NoError || bytes.size() > optionsSizeLimit)
        return {};
    const QJsonDocument doc = QJsonDocument::fromJson(bytes);
    if (!doc.isObject())
        return {};
    const QJsonObject values = doc.object();
    for (const auto *key : {"showRecents", "cacheThumbnails", "rememberActivity", "loadPlugins"})
        if (values.contains(key) && !values.value(key).isBool())
            return {};
    return values;
}

GSettings *desktopPrivacy(GSettingsSchemaSource *source, const char *requiredPath = nullptr) {
    auto *schema = source ? g_settings_schema_source_lookup(source, desktopSchema, TRUE) : nullptr;
    if (!schema)
        return nullptr;
    GSettings *settings = nullptr;
    const auto *path = g_settings_schema_get_path(schema);
    if (path && (!requiredPath || g_str_equal(path, requiredPath)) && g_settings_schema_has_key(schema, desktopKey)) {
        auto *key = g_settings_schema_get_key(schema, desktopKey);
        if (g_variant_type_equal(g_settings_schema_key_get_value_type(key), G_VARIANT_TYPE_BOOLEAN))
            settings = g_settings_new_full(schema, nullptr, nullptr);
        g_settings_schema_key_unref(key);
    }
    g_settings_schema_unref(schema);
    return settings;
}

// The destructive action must use the system schema as well as the default
// dconf profile. The ordinary GSettings search path can shadow a schema ID
// with a different key path or even a different default value.
GSettings *sharedDesktopPrivacy() {
    if (qEnvironmentVariableIsSet("DCONF_PROFILE") || qEnvironmentVariableIsSet("GSETTINGS_SCHEMA_DIR"))
        return nullptr;
    auto *backend = g_settings_backend_get_default();
    auto *point = g_io_extension_point_lookup(G_SETTINGS_BACKEND_EXTENSION_POINT_NAME);
    auto *dconf = point ? g_io_extension_point_get_extension_by_name(point, "dconf") : nullptr;
    const bool shared = backend && dconf && G_OBJECT_TYPE(backend) == g_io_extension_get_type(dconf);
    g_clear_object(&backend);
    constexpr auto schemaDir = FOLIO_SYSTEM_SCHEMA_DIR;
    if (!shared || !*schemaDir)
        return nullptr;
    auto *source = g_settings_schema_source_new_from_directory(schemaDir, nullptr, FALSE, nullptr);
    if (!source)
        return nullptr;
    auto *settings = desktopPrivacy(source, desktopPath);
    g_settings_schema_source_unref(source);
    return settings;
}

// Hold the data directory, never open or copy the history itself. Refuse a
// link, nonregular file or observed replacement rather than deleting it.
class RecentIndex {
public:
    explicit RecentIndex(const QString &path)
        : m_path(QFile::encodeName(path)), m_dirPath(QFile::encodeName(QFileInfo(path).absolutePath())),
          m_name(QFile::encodeName(QFileInfo(path).fileName())),
          m_dir(::open(m_dirPath.constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW)) {
        if (m_dir < 0) {
            m_safe = errno == ENOENT;
            return;
        }
        if (::fstat(m_dir, &m_parent) != 0 || m_parent.st_uid != geteuid() || (m_parent.st_mode & 0022))
            return;
        if (statEntry(m_original) != 0) {
            m_safe = errno == ENOENT;
            return;
        }
        m_found = true;
        m_safe = S_ISREG(m_original.st_mode) && m_original.st_uid == geteuid() && m_original.st_nlink == 1;
    }
    ~RecentIndex() { if (m_dir >= 0) ::close(m_dir); }
    RecentIndex(const RecentIndex &) = delete;
    RecentIndex &operator=(const RecentIndex &) = delete;
    bool safe() const { return m_safe; }

    bool clear() const {
        if (!m_safe)
            return false;
        struct stat now{};
        if (m_dir < 0)
            return ::lstat(m_path.constData(), &now) != 0 && errno == ENOENT;
        if (::lstat(m_dirPath.constData(), &now) != 0 || now.st_dev != m_parent.st_dev
            || now.st_ino != m_parent.st_ino || now.st_mode != m_parent.st_mode || now.st_uid != m_parent.st_uid)
            return false;
        if (statEntry(now) != 0)
            return errno == ENOENT;
        if (!m_found || now.st_dev != m_original.st_dev || now.st_ino != m_original.st_ino
            || now.st_mode != m_original.st_mode || now.st_uid != m_original.st_uid || now.st_nlink != 1
            || now.st_ctim.tv_sec != m_original.st_ctim.tv_sec || now.st_ctim.tv_nsec != m_original.st_ctim.tv_nsec)
            return false;
        // unlinkat never follows the leaf, including a replacement symlink.
        if (::unlinkat(m_dir, m_name.constData(), 0) != 0 && errno != ENOENT)
            return false;
        return statEntry(now) != 0 && errno == ENOENT;
    }

private:
    int statEntry(struct stat &entry) const { return ::fstatat(m_dir, m_name.constData(), &entry, AT_SYMLINK_NOFOLLOW); }
    const QByteArray m_path, m_dirPath, m_name;
    const int m_dir;
    struct stat m_parent{}, m_original{};
    bool m_found = false, m_safe = false;
};

enum class ClearResult { Cleared, RecordingOn, HistoryRetained };
} // namespace

Privacy &Privacy::instance() {
    static auto *const privacy = new Privacy(QCoreApplication::instance());
    return *privacy;
}

void Privacy::registerQmlType() {
    qmlRegisterSingletonType<Privacy>("Folio", 1, 0, "Privacy", [](QQmlEngine *, QJSEngine *) -> QObject * {
        auto *privacy = &instance();
        QQmlEngine::setObjectOwnership(privacy, QQmlEngine::CppOwnership);
        return privacy;
    });
}

Privacy::Privacy(QObject *parent)
    : QObject(parent),
      m_path(QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation) + "/folio/privacy.json"),
      m_desktop(sharedDesktopPrivacy()) {
    // Only the confirmed clear-and-stop action writes the optional desktop
    // setting. The ordinary Recents switch stays local to Folio.
    m_sharedDesktopSettings = m_desktop != nullptr;
    if (!m_desktop)
        m_desktop = desktopPrivacy(g_settings_schema_source_get_default());
    if (m_desktop) {
        g_signal_connect(m_desktop, "changed::remember-recent-files",
                         G_CALLBACK(+[](GSettings *, const gchar *, gpointer data) {
                             static_cast<Privacy *>(data)->readDesktopPolicy();
                         }), this);
        g_signal_connect(m_desktop, "writable-changed::remember-recent-files",
                         G_CALLBACK(+[](GSettings *, const gchar *, gpointer data) {
                             emit static_cast<Privacy *>(data)->changed();
                         }), this);
        m_desktopAllowsRecents = g_settings_get_boolean(m_desktop, desktopKey);
    }
    // A chooser or a second process can replace the settings file, so watch
    // and re-arm it and its parent. Check for drained I/O without blocking.
    connect(&m_watcher, &QFileSystemWatcher::fileChanged, this, &Privacy::readOptions);
    connect(&m_watcher, &QFileSystemWatcher::directoryChanged, this, &Privacy::readOptions);
    m_ioRetry.setInterval(100);
    connect(&m_ioRetry, &QTimer::timeout, this, [this] {
        if (checkFinishing())
            emit changed();
    });
    readOptions();
}

Privacy::~Privacy() {
    g_clear_object(&m_desktop);
}

void Privacy::setShowRecents(bool show) {
    setOption("showRecents", show);
}

bool Privacy::canClearRecents() const {
    return !m_clearingRecents && m_sharedDesktopSettings
           && (!g_settings_get_boolean(m_desktop, desktopKey) || g_settings_is_writable(m_desktop, desktopKey));
}

void Privacy::reportRecentsResult(const QPointer<QWindow> &initiator, const QString &message, bool error) {
    if (error)
        emit failed(message);
    else
        emit recentsCleared(message);
    // The window (or the calling app's chooser request) can close while
    // dconf is syncing. Another focused Folio window is not the initiator.
    const auto delivery = initiator && initiator->isVisible() ? Notifications::Delivery::BackgroundOnly
                                                            : Notifications::Delivery::Always;
    Notifications::instance()->send({tr("Privacy"), message, error}, nullptr, {}, delivery);
}

void Privacy::clearRecentsAndStopRecording(QWindow *initiator) {
    const QPointer<QWindow> window(initiator);
    if (!canClearRecents()) {
        reportRecentsResult(window, m_clearingRecents ? tr("Recent-file history is already being cleared.")
                                                     : tr("History not cleared. Desktop recording is unavailable or locked."), true);
        return;
    }
    const auto index = std::make_shared<RecentIndex>(FolderModel::recentFile());
    if (!index->safe()) {
        emit failed(tr("Couldn't safely clear the shared recent-file history. No settings changed."));
        return;
    }
    m_clearingRecents = true;
    if (!setOption("showRecents", false)) {
        m_clearingRecents = false;
        emit changed();
        return;
    }
    if (g_settings_get_boolean(m_desktop, desktopKey) && !g_settings_set_boolean(m_desktop, desktopKey, FALSE)) {
        m_clearingRecents = false;
        emit changed();
        reportRecentsResult(window, tr("History not cleared. Couldn't stop desktop recording."), true);
        return;
    }

    // Wait for desktop settings writes off the UI thread and re-read the
    // recording policy before removing the index.
    auto *work = new QFutureWatcher<ClearResult>(this);
    const auto running = std::make_shared<QEventLoopLocker>();
    connect(work, &QFutureWatcher<ClearResult>::finished, this, [this, work, running, window] {
        const auto result = work->result();
        work->deleteLater();
        m_clearingRecents = false;
        readDesktopPolicy();
        emit changed();
        if (result == ClearResult::RecordingOn)
            reportRecentsResult(window, tr("History not cleared. Couldn't stop desktop recording."), true);
        else if (result == ClearResult::HistoryRetained)
            reportRecentsResult(window, m_desktopAllowsRecents ? tr("History not cleared. Desktop recording is on.")
                                                               : tr("History not cleared. Desktop recording is off."), true);
        else if (m_desktopAllowsRecents)
            reportRecentsResult(window, tr("Desktop recording resumed. History was cleared."), true);
        else
            reportRecentsResult(window, tr("Recent-file history cleared. Desktop recording is off."), false);
    });
    work->setFuture(QtConcurrent::run([index] {
        g_settings_sync();
        auto *desktop = sharedDesktopPrivacy();
        const bool stopped = desktop && !g_settings_get_boolean(desktop, desktopKey);
        g_clear_object(&desktop);
        if (!stopped)
            return ClearResult::RecordingOn;
        return index->clear() ? ClearResult::Cleared : ClearResult::HistoryRetained;
    }));
}

void Privacy::setCacheThumbnails(bool cache) {
    setOption("cacheThumbnails", cache);
}

void Privacy::setRememberActivity(bool remember) {
    setOption("rememberActivity", remember);
}

void Privacy::setLoadPlugins(bool load) {
    setOption("loadPlugins", load);
}

bool Privacy::setOption(const QString &key, bool enabled) {
    // Merge a single option under a short writer lock, so two Folio
    // processes can't undo each other's choices. QSaveFile never exposes a
    // partial value, including after a failed save.
    if (QDir().mkpath(QFileInfo(m_path).absolutePath())) {
        QLockFile lock(m_path + ".lock");
        if (lock.tryLock(0)) {
            if (auto options = savedOptions(m_path)) {
                options->insert(key, enabled);
                const QByteArray bytes = QJsonDocument(*options).toJson(QJsonDocument::Compact);
                QSaveFile file(m_path);
                if (bytes.size() <= optionsSizeLimit && file.open(QIODevice::WriteOnly)
                    && file.write(bytes) == bytes.size() && file.commit()) {
                    lock.unlock();
                    readOptions();
                    return true;
                }
            }
        }
    }
    // MenuItem toggles optimistically before triggering its action. Bring
    // the checkmark back to the last actual setting on a refusal.
    emit changed();
    emit failed(tr("Couldn't save the privacy settings."));
    return false;
}

void Privacy::readOptions() {
    armPathWatch(m_watcher, {m_path}, true);
    const auto options = savedOptions(m_path);
    const auto allow = [&](const char *key) { return options && options->value(key).toBool(true); };
    const bool remember = allow("rememberActivity");
    const bool activityChanged = remember != m_rememberActivity;
    m_showRecents = allow("showRecents");
    m_wantThumbnailCache = allow("cacheThumbnails");
    m_rememberActivity = remember;
    m_loadPlugins = allow("loadPlugins");
    updatePolicies();
    if (activityChanged)
        emit rememberActivityChanged();
    emit changed();
}

void Privacy::readDesktopPolicy() {
    const bool allowed = g_settings_get_boolean(m_desktop, desktopKey);
    if (allowed == m_desktopAllowsRecents)
        return;
    m_desktopAllowsRecents = allowed;
    updatePolicies();
    emit changed();
}

quint64 Privacy::recentsRevision() {
    return recentsGate().revision.load();
}

quint64 Privacy::thumbnailCacheRevision() {
    return thumbnailGate().revision.load();
}

bool Privacy::accessRecents(quint64 revision, const std::function<bool()> &io) {
    return recentsGate().use(revision, io);
}

bool Privacy::accessThumbnailCache(quint64 revision, const std::function<bool()> &io) {
    return thumbnailGate().use(revision, io);
}

void Privacy::updatePolicies() {
    const bool recentsChanged = recentsGate().request(m_showRecents && m_desktopAllowsRecents);
    const bool thumbnailChanged = thumbnailGate().request(m_wantThumbnailCache);
    checkFinishing();
    if (recentsChanged)
        emit recentsAllowedChanged();
    if (thumbnailChanged)
        emit thumbnailEpochChanged();
}

bool Privacy::checkFinishing() {
    const bool finishingRecents = recentsGate().finishing(), finishingCache = thumbnailGate().finishing();
    const bool changed = finishingRecents != m_finishingRecents || finishingCache != m_finishingCache;
    m_finishingRecents = finishingRecents;
    m_finishingCache = finishingCache;
    if (finishingRecents || finishingCache) {
        if (!m_ioRetry.isActive())
            m_ioRetry.start();
    } else {
        m_ioRetry.stop();
    }
    return changed;
}

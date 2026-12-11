#pragma once

#include <QFileSystemWatcher>
#include <QObject>
#include <QPointer>
#include <QTimer>
#include <QWindow>
#include <functional>

struct _GSettings;

// Preferences shared by Files, its chooser and its separate preview process.
// Only the UI thread uses this object; workers read the published policy.
class Privacy : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool showRecents READ showRecents WRITE setShowRecents NOTIFY changed)
    Q_PROPERTY(bool desktopAllowsRecents READ desktopAllowsRecents NOTIFY changed)
    Q_PROPERTY(bool finishingRecents READ finishingRecents NOTIFY changed)
    Q_PROPERTY(bool canClearRecents READ canClearRecents NOTIFY changed)
    Q_PROPERTY(bool cacheThumbnails READ cacheThumbnails WRITE setCacheThumbnails NOTIFY changed)
    Q_PROPERTY(bool finishingCache READ finishingCache NOTIFY changed)
    Q_PROPERTY(QString thumbnailEpoch READ thumbnailEpoch NOTIFY thumbnailEpochChanged)
    Q_PROPERTY(bool rememberActivity READ rememberActivity WRITE setRememberActivity NOTIFY changed)
    Q_PROPERTY(bool loadPlugins READ loadPlugins WRITE setLoadPlugins NOTIFY changed)

public:
    static Privacy &instance();
    static void registerQmlType();

    bool showRecents() const { return m_showRecents; }
    void setShowRecents(bool show);
    bool desktopAllowsRecents() const { return m_desktopAllowsRecents; }
    bool finishingRecents() const { return m_finishingRecents; }
    bool canClearRecents() const;
    Q_INVOKABLE void clearRecentsAndStopRecording(QWindow *initiator);
    bool cacheThumbnails() const { return thumbnailCacheAllowed(); }
    bool finishingCache() const { return m_finishingCache; }
    QString thumbnailEpoch() const { return QString::number(thumbnailCacheRevision()); }
    void setCacheThumbnails(bool cache);
    bool rememberActivity() const { return m_rememberActivity; }
    void setRememberActivity(bool remember);
    bool loadPlugins() const { return m_loadPlugins; }
    void setLoadPlugins(bool load);

    // An even revision allows Recents. A reader retains its starting
    // revision so even a quick off/on can't revive an old result.
    static quint64 recentsRevision();
    static bool recentsAllowed() { return recentsRevision() % 2 == 0; }
    // A toggle retires old thumbnail requests without deleting cached files.
    // Previews read directly from the source don't depend on this policy.
    static quint64 thumbnailCacheRevision();
    static bool thumbnailCacheAllowed() { return thumbnailCacheRevision() % 2 == 0; }
    static bool canCacheThumbnails(quint64 revision) {
        return revision % 2 == 0 && revision == thumbnailCacheRevision();
    }
    // Linearize admission to actual opens and writes. Revocation closes
    // admission immediately and waits for already-admitted I/O off the UI
    // thread before the menu reports that the change has finished.
    static bool accessRecents(quint64 revision, const std::function<bool()> &io);
    static bool accessThumbnailCache(quint64 revision, const std::function<bool()> &io);

signals:
    void changed();
    void recentsAllowedChanged();
    void thumbnailEpochChanged();
    void rememberActivityChanged();
    void recentsCleared(const QString &message);
    void failed(const QString &message);

private:
    explicit Privacy(QObject *parent);
    ~Privacy() override;
    bool setOption(const QString &key, bool enabled);
    void reportRecentsResult(const QPointer<QWindow> &initiator, const QString &message, bool error);
    void readOptions();
    void readDesktopPolicy();
    void updatePolicies();
    bool checkFinishing();

    QString m_path;
    QFileSystemWatcher m_watcher;
    QTimer m_ioRetry;
    _GSettings *m_desktop = nullptr;
    bool m_showRecents = true;
    bool m_desktopAllowsRecents = true;
    bool m_sharedDesktopSettings = false;
    bool m_wantThumbnailCache = true;
    bool m_rememberActivity = true;
    bool m_loadPlugins = true;
    bool m_finishingRecents = false;
    bool m_finishingCache = false;
    bool m_clearingRecents = false;
};

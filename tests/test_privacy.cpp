#include "test_helpers.h"

#include "chooser.h"

#include <QDBusConnection>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLockFile>
#include <QSaveFile>
#include <QSemaphore>
#include <QTemporaryFile>
#include <QtConcurrent/QtConcurrentRun>
#include <sys/inotify.h>

#undef signals
#include <gio/gio.h>
#define signals Q_SIGNALS

class PrivacyNotificationReceiver : public QObject {
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.Notifications")
public:
    QList<Notifications::Note> received;

public slots:
    QStringList GetCapabilities() const { return {}; }
    uint Notify(const QString &, uint, const QString &, const QString &summary, const QString &body,
                const QStringList &, const QVariantMap &hints, int) {
        received.append({summary, body, hints.value("urgency").toUInt() == 2});
        return uint(received.size());
    }
};

class PrivacyTests : public FolioTestBase {
    Q_OBJECT

    QString optionsFile() const { return settings.filePath("folio/privacy.json"); }

    QJsonObject options() const { return QJsonDocument::fromJson(contents(optionsFile())).object(); }

    void writeOption(const QString &key, bool value)
    {
        auto values = options();
        values.insert(key, value);
        const auto bytes = QJsonDocument(values).toJson(QJsonDocument::Compact);
        QSaveFile file(optionsFile());
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write(bytes), bytes.size());
        QVERIFY(file.commit());
    }

    static QByteArray recentBookmark(const QString &path)
    {
        return "<xbel><bookmark href=\"" + QUrl::fromLocalFile(path).toEncoded()
               + "\" visited=\"2026-03-01T10:00:00Z\"/></xbel>";
    }

    static void writeDemoPlugin(const QString &folder)
    {
        writePlugin(folder, "demo", R"({
            "folio":1, "poll":{"command":["./report"]},
            "section":{"title":"Demo", "rows":"opened"}, "view":{"title":"Demo"}
        })", {{"report", R"(#!/bin/sh
printf 'ran\n' >> "$FOLIO_PLUGIN_DIR/polled"
printf '%s\n' '{"items":[{"id":"one","name":"One"},{"id":"two","name":"Two"}]}'
)"}});
    }

    static qsizetype openedRows(const Plugins &plugins)
    {
        return plugins.sections().value(0).toMap().value("rows").toList().size();
    }

    void checkPrivacyInChooser(const QString &file, bool closeDuringClear)
    {
        const QString folder = QFileInfo(file).absolutePath();
        const QString xbel = FolderModel::recentFile();
        const auto history = contents(xbel);
        const auto prefs = options();
        QVERIFY(!history.isEmpty());
        FolioWindowFixture f(folder, folder, "list", QSize(875, 600), 2);
        QVERIFY(f.ready);

        QList<uint> replies;
        QVariantMap answer;
        ChooserRequest request;
        request.title = "Open a file";
        request.folder = folder;
        ChooserDialog dialog(request, ":1.42", [&](uint code, const QVariantMap &results) {
            replies << code;
            answer = results;
        });
        auto *backend = f.windows->open(folder, QFileInfo(file).fileName(), &dialog);
        QVERIFY(backend);
        QPointer<QQuickWindow> window = qobject_cast<QQuickWindow *>(QGuiApplication::topLevelWindows().last());
        QVERIFY(window && window != f.window);
        const auto closeChooser = qScopeGuard([&] {
            if (window && window->isVisible())
                window->close();
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        });
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowFocused(window));
        QTRY_VERIFY(window->property("settled").toBool());
        QTRY_COMPARE(backend->folder()->selectedPaths(), QStringList{file});
        const auto *pane = window->property("activePane").value<QQuickItem *>();
        QVERIFY(pane);
        QTRY_COMPARE(pane->property("loadedPath").toString(), folder);

        const auto sidebar = findVisibleItem(window->contentItem(), [](QQuickItem *item) {
            return item->metaObject()->indexOfMethod("focusSidebar()") >= 0;
        });
        auto *buttons = findViewButtons(sidebar);
        QVERIFY(buttons);
        auto *menu = buttons->findChild<QObject *>("privacyMenu");
        QVERIFY(menu);
        QTest::keyClick(window, Qt::Key_Comma, Qt::ControlModifier);
        QTRY_VERIFY(menu->property("opened").toBool());
        QTest::keyClick(window, Qt::Key_Up);
        QCOMPARE(menu->property("currentIndex").toInt(), 4);
        QTest::keyClick(window, Qt::Key_Return);
        const auto confirmation = [&] {
            return window ? findVisibleItem(window->contentItem(), [](QQuickItem *item) {
                return item->property("title").toString() == "Clear recent-file history?";
            }) : nullptr;
        };
        QTRY_VERIFY(confirmation());

        if (!closeDuringClear) {
            for (const auto &label : {QStringLiteral("Cancel"), QStringLiteral("Clear and Stop Recording")}) {
                QTRY_VERIFY(window->activeFocusItem() && window->activeFocusItem()->property("text").toString() == label);
                for (auto key : {Qt::Key_Return, Qt::Key_Enter}) {
                    for (auto modifier : {Qt::ShiftModifier, Qt::ControlModifier, Qt::AltModifier, Qt::MetaModifier}) {
                        QTest::keyClick(window, key, modifier | (key == Qt::Key_Enter ? Qt::KeypadModifier : Qt::NoModifier));
                        QVERIFY2(replies.isEmpty(), "The OpenFile request must stay pending under the privacy prompt");
                        QVERIFY2(confirmation(), "Modified Return or Enter must leave the privacy confirmation open");
                    }
                }
                QTest::keyClick(window, Qt::Key_Tab);
            }
            QTest::keyClick(window, Qt::Key_Escape);
            QTRY_VERIFY(!confirmation());
            QVERIFY(window && window->isVisible() && replies.isEmpty());
            QCOMPARE(options(), prefs);
            QCOMPARE(contents(xbel), history);
            QVERIFY(Privacy::instance().desktopAllowsRecents());
            // The very same shortcut still answers after the prompt closes.
            QTest::keyClick(window, Qt::Key_Return, Qt::ControlModifier);
            QTRY_COMPARE(replies, QList<uint>{0});
            QCOMPARE(answer.value("uris").toStringList(), QStringList{QUrl::fromLocalFile(file).toString(QUrl::FullyEncoded)});
            return;
        }

        // The dconf integration launcher owns a private bus. Observe the
        // actual Notify call here instead of the ordinary sender fake.
        QDBusConnection bus = QDBusConnection::sessionBus();
        PrivacyNotificationReceiver notifications;
        const QString service = QStringLiteral("org.freedesktop.Notifications");
        const QString object = QStringLiteral("/org/freedesktop/Notifications");
        QVERIFY(bus.registerObject(object, &notifications, QDBusConnection::ExportAllSlots));
        const auto unexport = qScopeGuard([&] { bus.unregisterObject(object); });
        QVERIFY(bus.registerService(service));
        const auto unregister = qScopeGuard([&] { bus.unregisterService(service); });
        Notifications::setSender({});
        const auto restoreSender = qScopeGuard([&] {
            Notifications::setSender([this](const Notifications::Note &note) {
                notes << note;
                return uint(notes.size());
            });
        });

        f.window->requestActivate();
        QVERIFY(QTest::qWaitForWindowFocused(f.window));
        QCOMPARE(QGuiApplication::focusWindow(), f.window.data());
        const QSignalSpy cleared(&Privacy::instance(), &Privacy::recentsCleared);
        QVERIFY(QMetaObject::invokeMethod(confirmation(), "accept"));
        // Same cancellation path as an authenticated caller's Request.Close.
        // No completion event can have run before the caller closes it.
        QVERIFY(dialog.closeFor(":1.42"));
        QCOMPARE(replies, QList<uint>{1});
        QVERIFY(!window || !window->isVisible());
        QCOMPARE(cleared.size(), 0);
        QTRY_COMPARE(cleared.size(), 1);
        QCOMPARE(QGuiApplication::focusWindow(), f.window.data());
        QVERIFY(!QFileInfo::exists(xbel));
        QCOMPARE(contents(file), QByteArray("document"));
        QTRY_COMPARE_WITH_TIMEOUT(notifications.received.size(), 1, 1500);
        QCOMPARE(notifications.received.first().summary, QString("Privacy"));
        QCOMPARE(notifications.received.first().body, QString("Recent-file history cleared. Desktop recording is off."));
        QVERIFY(!notifications.received.first().urgent);
    }

private slots:
    void initTestCase()
    {
        if (qgetenv("GSETTINGS_BACKEND") == "dconf") {
            const auto home = qgetenv("FOLIO_TEST_DCONF_HOME");
            QVERIFY(!home.isEmpty() && home == qgetenv("HOME"));
            if (qEnvironmentVariableIsSet("DCONF_PROFILE"))
                QCOMPARE(qgetenv("DCONF_PROFILE"), home + "/alternate-profile");
            if (qEnvironmentVariableIsSet("GSETTINGS_SCHEMA_DIR"))
                QCOMPARE(qgetenv("GSETTINGS_SCHEMA_DIR"), home + "/shadow/glib-2.0/schemas");
            if (qEnvironmentVariableIsSet("FOLIO_TEST_XDG_SCHEMA_SHADOW"))
                QCOMPARE(qgetenv("XDG_DATA_DIRS"), home + "/shadow:/usr/local/share:/usr/share");
            QCOMPARE(qgetenv("DBUS_SYSTEM_BUS_ADDRESS"), "unix:path=" + home + "/no-system-bus");
            QVERIFY(qgetenv("DBUS_SESSION_BUS_ADDRESS").startsWith("unix:"));
            // Pin GLib's config root before FolioTestBase changes the Qt root.
            QCOMPARE(QByteArray(g_get_user_config_dir()), home + "/config");
        }
        FolioTestBase::initTestCase();
        // A failed read at startup isn't a new profile. Initialize privacy
        // in the suite's config before the slots switch XDG_CONFIG_HOME.
        QTemporaryDir home;
        QVERIFY(home.isValid());
        const QString file = home.filePath("file.txt"), xbel = home.filePath("recently-used.xbel");
        write(file, "file");
        write(xbel, recentBookmark(file));
        QVERIFY(QDir(settings.path()).mkpath("folio"));
        write(optionsFile(), "{\"showRecents\":true,");
        QVERIFY(FolderModel::listRecent(xbel, false).isEmpty());
        QVERIFY(!Privacy::instance().loadPlugins());
        QVERIFY(!Privacy::thumbnailCacheAllowed());
        writeOption("showRecents", true);
        QTRY_COMPARE(FolderModel::listRecent(xbel, false).size(), 1);
    }

    void turningOffRecentsClearsOpenViewsAndDoesNotReadHistory()
    {
        QTemporaryDir home;
        QVERIFY(home.isValid());
        const auto data = dataHomeAt(home.path());
        const QString file = home.filePath("document.txt");
        write(file, "document");
        const QByteArray history = recentBookmark(file);
        const QString xbel = FolderModel::recentFile();
        write(xbel, history);

        Places places(home.path());
        const auto showingRecents = [&] {
            const auto views = places.views();
            return std::any_of(views.begin(), views.end(), [](const QVariant &row) {
                return row.toMap().value("path") == FolderModel::recentPath();
            });
        };
        FolderModel first, second;
        QVERIFY(showingRecents());
        first.setPath(FolderModel::recentPath());
        second.setPath(FolderModel::recentPath());
        QTRY_COMPARE(first.count(), 1);
        QTRY_COMPARE(second.count(), 1);
        first.selectOnly(0);

        writeOption("showRecents", false);
        QTRY_VERIFY_WITH_TIMEOUT(!showingRecents(), 1000);
        QCOMPARE(first.count(), 0);
        QCOMPARE(second.count(), 0);
        QVERIFY(first.selectedPaths().isEmpty());
        QVERIFY(!first.loading());
        const auto views = places.views();
        QCOMPARE(views.size(), 1);
        QCOMPARE(views.first().toMap().value("icon").toString(), QString("trash"));

        // Prove the reader doesn't open XBEL, not just that it drops the rows.
        const int observer = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
        QVERIFY(observer >= 0);
        const auto closeObserver = qScopeGuard([&] { ::close(observer); });
        QVERIFY(inotify_add_watch(observer, QFile::encodeName(xbel).constData(), IN_OPEN) >= 0);
        QVERIFY(FolderModel::listRecent(xbel, false).isEmpty());
        FolderModel fresh;
        fresh.setPath(FolderModel::recentPath());
        fresh.setQuery("document");
        fresh.setQuery({});
        fresh.reload();
        QVERIFY(FolderModel::listingPool().waitForDone(1000));
        QCoreApplication::processEvents();
        QCOMPARE(fresh.count(), 0);
        char events[1024];
        QCOMPARE(::read(observer, events, sizeof(events)), ssize_t(-1));
        QCOMPARE(errno, EAGAIN);
        QCOMPARE(contents(xbel), history);

        writeOption("showRecents", true);
        QTRY_VERIFY(showingRecents());
        QTRY_COMPARE(first.count(), 1);
        QTRY_COMPARE(second.count(), 1);
        QTRY_COMPARE(fresh.count(), 1);
        QVERIFY(::read(observer, events, sizeof(events)) > 0);
    }

    void recentsOptOutRemovesWatches_data()
    {
        QTest::addColumn<bool>("directory");
        QTest::newRow("regular-index") << false;
        QTest::newRow("directory-at-index-path") << true;
    }

    void recentsOptOutRemovesWatches()
    {
        QFETCH(bool, directory);
        QTemporaryDir home;
        QVERIFY(home.isValid());
        const auto data = dataHomeAt(home.path());
        const QString xbel = FolderModel::recentFile();
        const QString file = home.filePath("file.txt");
        write(file, "file");
        if (directory)
            QVERIFY(QDir().mkdir(xbel));
        else
            write(xbel, recentBookmark(file));

        auto &privacy = Privacy::instance();
        const auto restore = qScopeGuard([&] { privacy.setShowRecents(true); });
        QVERIFY(Privacy::recentsAllowed());
        FolderModel model;
        model.setPath(FolderModel::recentPath());
        QTRY_VERIFY(!model.loading());
        if (!directory)
            QCOMPARE(model.m_watcher.files(), QStringList{xbel});

        privacy.setShowRecents(false);
        QVERIFY(!Privacy::recentsAllowed());
        QVERIFY(model.m_watcher.files().isEmpty());
        QVERIFY(model.m_watcher.directories().isEmpty());
        QCOMPARE(model.count(), 0);
        privacy.setShowRecents(true);
        if (directory)
            QVERIFY(model.m_watcher.directories().isEmpty());
        else
            QCOMPARE(model.m_watcher.files(), QStringList{xbel});
    }

    void sidebarPrivacyMenuTogglesRecents()
    {
        QTemporaryDir home;
        QVERIFY(home.isValid());
        const auto data = dataHomeAt(home.path());
        const QString file = home.filePath("document.txt");
        write(file, "document");
        write(FolderModel::recentFile(), recentBookmark(file));
        FolioWindowFixture f(home.path(), home.path(), "list", QSize(875, 600), 2);
        QVERIFY(f.ready);
        QQuickItem *buttons = findViewButtons(f.sidebar);
        QVERIFY(buttons);
        QQuickItem *button = findChildProp(buttons, "glyph", "privacy");
        QVERIFY(button);
        QCOMPARE(button->property("text").toString(), QString("Privacy"));
        QObject *menu = buttons->findChild<QObject *>("privacyMenu");
        QVERIFY(menu);

        f.backend->navigate(FolderModel::recentPath());
        QTRY_COMPARE(f.backend->folder()->count(), 1);
        clickItem(f.window, button);
        QTRY_VERIFY(menu->property("opened").toBool());
        QQuickItem *entry = menuItemAt(menu, 0);
        QVERIFY(entry);
        QCOMPARE(entry->property("text").toString(), QString("Show recent files"));
        QVERIFY(entry->property("checked").toBool());
        clickMenuItem(f.window, menu, 0);
        QTRY_COMPARE(f.backend->folder()->count(), 0);
        QVERIFY(!options().value("showRecents").toBool(true));

        QTest::keyClick(f.window, Qt::Key_Comma, Qt::ControlModifier);
        QTRY_VERIFY(menu->property("opened").toBool());
        QVERIFY(!entry->property("checked").toBool());
        QTest::keyClick(f.window, Qt::Key_Down);
        QTest::keyClick(f.window, Qt::Key_Return);
        QTRY_COMPARE(f.backend->folder()->count(), 1);
        QVERIFY(options().value("showRecents").toBool());
    }

    void sidebarDismissesRecentsUntilRestoredFromPrivacy()
    {
        QTemporaryDir home;
        QVERIFY(home.isValid());
        const auto data = dataHomeAt(home.path());
        const QString file = home.filePath("document.txt"), xbel = FolderModel::recentFile();
        write(file, "document");
        const auto history = recentBookmark(file);
        write(xbel, history);
        const auto restore = qScopeGuard([] { Privacy::instance().setShowRecents(true); });
        FolioWindowFixture f(home.path(), home.path(), "list", QSize(875, 600), 2);
        QVERIFY(f.ready);
        const auto recentRow = [&] {
            return findVisibleItem(f.sidebar, [](QQuickItem *item) {
                return item->property("glyph").toString() == "recent";
            });
        };
        auto *row = recentRow();
        QVERIFY(row);
        auto *dismiss = findChildProp(row, "glyph", "close");
        QVERIFY(dismiss);
        QTest::mouseMove(f.window, row->mapToScene(row->boundingRect().center()).toPoint());
        QTRY_VERIFY_WITH_TIMEOUT(dismiss->isVisible(), 750);
        QCOMPARE(dismiss->property("text").toString(), QString("Hide Recents"));
        clickItem(f.window, dismiss);
        QTRY_VERIFY(!recentRow());
        QCOMPARE(f.backend->path(), home.path());
        QCOMPARE(contents(xbel), history);

        auto *buttons = findViewButtons(f.sidebar);
        QVERIFY(buttons);
        auto *menu = buttons->findChild<QObject *>("privacyMenu");
        QVERIFY(menu);
        QTest::keyClick(f.window, Qt::Key_Comma, Qt::ControlModifier);
        QTRY_VERIFY(menu->property("opened").toBool());
        QVERIFY(!menuItemAt(menu, 0)->property("checked").toBool());
        clickMenuItem(f.window, menu, 0);
        QTRY_VERIFY(recentRow());

        f.backend->navigate(FolderModel::recentPath());
        QTRY_COMPARE(f.backend->folder()->count(), 1);
        QVERIFY(QMetaObject::invokeMethod(f.sidebar, "focusSidebar"));
        QTest::keyClick(f.window, Qt::Key_Delete);
        QTRY_VERIFY(!recentRow());
        QCOMPARE(f.backend->folder()->count(), 0);
        QCOMPARE(contents(xbel), history);
    }

    void clearRecentsAndStopRecording_data()
    {
        QTest::addColumn<QString>("indexKind");
        QTest::addColumn<bool>("recording");
        if (qgetenv("GSETTINGS_BACKEND") == "memory") {
            QTest::newRow("memory-recording-on") << QString("file") << true;
            QTest::newRow("memory-recording-off") << QString("file") << false;
            return;
        }
        if (qEnvironmentVariableIsSet("DCONF_PROFILE")) {
            QTest::newRow("alternate-profile-recording-on") << QString("file") << true;
            QTest::newRow("alternate-profile-recording-off") << QString("file") << false;
            return;
        }
        if (qEnvironmentVariableIsSet("GSETTINGS_SCHEMA_DIR")) {
            QTest::newRow("schema-override-recording-on") << QString("file") << true;
            QTest::newRow("schema-override-recording-off") << QString("file") << false;
            return;
        }
        if (qEnvironmentVariableIsSet("FOLIO_TEST_XDG_SCHEMA_SHADOW")) {
            QTest::newRow("schema-in-earlier-xdg-data-dir") << QString("file") << true;
            return;
        }
        QTest::newRow("regular-index") << QString("file") << true;
        QTest::newRow("already-stopped") << QString("file") << false;
        QTest::newRow("already-empty") << QString("absent") << true;
        QTest::newRow("refuse-symlink") << QString("symlink") << true;
        QTest::newRow("refuse-directory") << QString("directory") << true;
        QTest::newRow("refuse-hardlink") << QString("hardlink") << true;
        QTest::newRow("failed-privacy-save") << QString("locked") << true;
        QTest::newRow("recording-resumed-before-delivery") << QString("resume") << true;
        QTest::newRow("failed-delete-in-window") << QString("read-only") << true;
        QTest::newRow("failed-delete-in-split") << QString("split") << true;
        QTest::newRow("failed-delete-after-window-closes") << QString("closed") << true;
        QTest::newRow("chooser-keeps-request-pending-during-confirmation") << QString("chooser-modal") << true;
        QTest::newRow("closed-chooser-notifies-with-other-window-focused") << QString("chooser-close") << true;
    }

    void clearRecentsAndStopRecording()
    {
        QFETCH(QString, indexKind);
        QFETCH(bool, recording);
        // Never invoke the destructive action unless both the recording
        // policy and the history location belong to the fixture.
        const bool memory = qgetenv("GSETTINGS_BACKEND") == "memory";
        const bool schemaOverride = !memory && qEnvironmentVariableIsSet("GSETTINGS_SCHEMA_DIR");
        const bool xdgShadow = !memory && qEnvironmentVariableIsSet("FOLIO_TEST_XDG_SCHEMA_SHADOW");
        if (!memory) {
            QCOMPARE(qgetenv("GSETTINGS_BACKEND"), QByteArray("dconf"));
            QCOMPARE(initialXdgConfigHome, qgetenv("FOLIO_TEST_DCONF_HOME") + "/config");
        }
        auto *source = g_settings_schema_source_get_default();
        auto *schema = source ? g_settings_schema_source_lookup(source, "org.gnome.desktop.privacy", TRUE) : nullptr;
        if (!memory)
            QVERIFY2(schema && g_settings_schema_has_key(schema, "remember-recent-files"),
                     "The dconf integration test requires the desktop privacy schema");
        if (!schema)
            QSKIP("The optional GNOME desktop privacy schema isn't installed");
        const auto releaseSchema = qScopeGuard([&] { g_settings_schema_unref(schema); });
        if (!g_settings_schema_has_key(schema, "remember-recent-files"))
            QSKIP("The desktop privacy schema doesn't have remember-recent-files");
        if (schemaOverride || xdgShadow)
            QCOMPARE(QByteArray(g_settings_schema_get_path(schema)), QByteArray("/org/folio/test/privacy/"));
        auto *desktop = g_settings_new_full(schema, nullptr, nullptr);
        const auto restorePolicy = qScopeGuard([&] {
            g_settings_reset(desktop, "remember-recent-files");
            g_object_unref(desktop);
            Privacy::instance().setShowRecents(true);
        });
        QVERIFY(g_settings_set_boolean(desktop, "remember-recent-files", recording));
        QTRY_COMPARE(Privacy::instance().desktopAllowsRecents(), recording);
        QTemporaryDir home;
        QVERIFY(home.isValid());
        const auto data = dataHomeAt(home.path());
        const QString xbel = FolderModel::recentFile(), file = home.filePath("document.txt");
        QVERIFY(xbel.startsWith(home.path() + '/'));
        write(file, "document");
        const auto history = recentBookmark(file);
        const bool locked = indexKind == "locked";
        const bool resumed = indexKind == "resume";
        const bool closed = indexKind == "closed";
        const bool split = indexKind == "split";
        const bool narrow = split || indexKind == "read-only";
        const bool readOnly = closed || narrow;
        const bool chooser = indexKind == "chooser-modal" || indexKind == "chooser-close";
        if (indexKind == "file" || locked || resumed || readOnly || chooser)
            write(xbel, history);
        else if (indexKind == "symlink")
            QVERIFY(QFile::link(file, xbel));
        else if (indexKind == "directory")
            QVERIFY(QDir().mkdir(xbel));
        else if (indexKind == "hardlink")
            QCOMPARE(::link(QFile::encodeName(file).constData(), QFile::encodeName(xbel).constData()), 0);

        if (chooser) {
            checkPrivacyInChooser(file, indexKind == "chooser-close");
            return;
        }
        if (narrow) {
            QVERIFY(QDir(slotConfig->path()).mkpath("omarchy"));
            write(slotConfig->filePath("omarchy/shell.toml"), "[font]\nbase-size = 24\n");
        }
        FolioWindowFixture f(home.path(), home.path(), "list", narrow ? QSize(720, 460) : QSize(875, 600),
                             indexKind == "absent" ? 1 : 2, split ? 1 : 0);
        QVERIFY(f.ready);
        if (narrow) {
            f.theme.followSystemFont();
            QCOMPARE(f.theme.textScale(), 2.0);
            QCOMPARE(f.window->size(), QSize(720, 460));
        }
        auto *buttons = findViewButtons(f.sidebar);
        QVERIFY(buttons);
        auto *menu = buttons->findChild<QObject *>("privacyMenu");
        QVERIFY(menu);
        const auto confirm = [&] {
            return findVisibleItem(f.window->contentItem(), [](QQuickItem *item) {
                return item->property("title").toString() == "Clear recent-file history?";
            });
        };
        const auto chooseClear = [&] {
            for (int i = 0; i < menu->property("count").toInt() && menu->property("currentIndex").toInt() != 4; ++i)
                QTest::keyClick(f.window, Qt::Key_Up);
            QCOMPARE(menu->property("currentIndex").toInt(), 4);
            QTest::keyClick(f.window, Qt::Key_Return);
        };
        const auto before = options();
        QTest::keyClick(f.window, Qt::Key_Comma, Qt::ControlModifier);
        QTRY_VERIFY(menu->property("opened").toBool());
        auto *entry = menuItemAt(menu, 4);
        QVERIFY(entry);
        QCOMPARE(entry->property("text").toString(), QString("Clear Recents and stop recording…"));
        if (memory || qEnvironmentVariableIsSet("DCONF_PROFILE") || schemaOverride) {
            QVERIFY2(!entry->isEnabled(), "An isolated settings store cannot stop shared desktop recording");
            QSignalSpy failed(&Privacy::instance(), &Privacy::failed);
            Privacy::instance().clearRecentsAndStopRecording(f.window);
            QCOMPARE(failed.size(), 1);
            QCOMPARE(failed.first().first().toString(), QString("History not cleared. Desktop recording is unavailable or locked."));
            QCOMPARE(options(), before);
            QCOMPARE(bool(g_settings_get_boolean(desktop, "remember-recent-files")), recording);
            QCOMPARE(contents(xbel), history);
            QCOMPARE(contents(file), QByteArray("document"));
            return;
        }
        QVERIFY2(entry->isEnabled(), "Clear Recents and stop recording must be available on dconf");
        chooseClear();
        QTRY_VERIFY(confirm());
        QVERIFY(confirm()->property("erasing").toBool());
        if (narrow) {
            auto *dialog = confirm();
            auto *card = dialog->findChild<QQuickItem *>("dialogCard");
            QVERIFY(card);
            auto *message = findVisibleItem(card, [&](QQuickItem *item) {
                return item->property("text") == dialog->property("message");
            });
            auto *confirmButton = findChildProp(dialog, "text", "Clear and Stop Recording");
            QVERIFY(message && confirmButton);
            const auto fits = [&](QQuickItem *item) {
                return card->boundingRect().contains(item->mapRectToItem(card, item->boundingRect()));
            };
            QTRY_VERIFY2_WITH_TIMEOUT(fits(message) && fits(confirmButton),
                                      "The deletion warning and its action must both fit at minimum size", 1500);
        }
        if (indexKind == "file" && recording && !xdgShadow) {
            QTest::keyClick(f.window, Qt::Key_Return, Qt::ShiftModifier);
            QVERIFY2(confirm(), "Shift+Return must not dismiss the Files privacy confirmation");
            QTest::keyClick(f.window, Qt::Key_Enter, Qt::KeypadModifier);
        } else {
            QTest::keyClick(f.window, Qt::Key_Return);
        }
        QTRY_VERIFY(!confirm());
        QCOMPARE(options(), before);
        QCOMPARE(bool(g_settings_get_boolean(desktop, "remember-recent-files")), recording);
        if (indexKind == "file" || locked || resumed || readOnly)
            QCOMPARE(contents(xbel), history);

        QLockFile lock(optionsFile() + ".lock");
        if (locked)
            QVERIFY(lock.tryLock(0));
        QTest::keyClick(f.window, Qt::Key_Comma, Qt::ControlModifier);
        QTRY_VERIFY(menu->property("opened").toBool());
        chooseClear();
        QTRY_VERIFY(confirm());
        auto *button = findChildProp(confirm(), "text", "Clear and Stop Recording");
        QVERIFY(button && button->property("destructive").toBool());
        QSignalSpy failed(&Privacy::instance(), &Privacy::failed);
        QSignalSpy cleared(&Privacy::instance(), &Privacy::recentsCleared);
        const auto mode = QFile::permissions(home.path());
        const auto restoreMode = qScopeGuard([&] { if (readOnly) QFile::setPermissions(home.path(), mode); });
        if (readOnly) {
            QVERIFY(QFile::setPermissions(home.path(), QFileDevice::ReadOwner | QFileDevice::ExeOwner));
            QTemporaryFile probe(home.filePath("write-probe-XXXXXX"));
            if (probe.open())
                QSKIP("This user can write to the read-only fixture");
        }
        if (resumed || closed) {
            // Use the dialog's real acceptance path, and finish the worker
            // without dispatching its GUI completion event yet.
            QVERIFY(QMetaObject::invokeMethod(confirm(), "accept"));
            if (closed)
                QVERIFY(f.window->close());
            QVERIFY(QThreadPool::globalInstance()->waitForDone(3000));
            if (resumed) {
                QVERIFY(!QFileInfo::exists(xbel));
                QVERIFY(g_settings_set_boolean(desktop, "remember-recent-files", TRUE));
                g_settings_sync();
            }
        } else if (narrow) {
            QVERIFY(QMetaObject::invokeMethod(confirm(), "accept"));
        } else {
            clickItem(f.window, button);
        }
        if (resumed) {
            QTRY_COMPARE_WITH_TIMEOUT(failed.size(), 1, 1500);
            QCOMPARE(cleared.size(), 0);
            QVERIFY(g_settings_get_boolean(desktop, "remember-recent-files"));
            QCOMPARE(failed.first().first().toString(), QString("Desktop recording resumed. History was cleared."));
        } else if (readOnly) {
            QTRY_COMPARE(failed.size(), 1);
            QCOMPARE(cleared.size(), 0);
            QVERIFY(!g_settings_get_boolean(desktop, "remember-recent-files"));
            QCOMPARE(contents(xbel), history);
            if (closed) {
                QTRY_COMPARE_WITH_TIMEOUT(notes.size(), 1, 1500);
                QCOMPARE(notes.first().body, QString("History not cleared. Desktop recording is off."));
                QVERIFY(notes.first().urgent);
            } else {
                const QString warning = "History not cleared. Desktop recording is off.";
                QQuickItem *label = nullptr;
                QTRY_VERIFY(label = findVisibleItem(f.window->contentItem(), [&](QQuickItem *item) {
                    return item->inherits("QQuickText") && item->property("text").toString() == warning;
                }));
                QTRY_VERIFY2(!label->property("truncated").toBool(), "Both parts of the outcome must be readable without hover");
                QVERIFY(label->property("contentHeight").toReal() <= label->height());
                const QRectF viewport(0, 0, f.window->width(), f.window->height());
                QVERIFY(viewport.contains(label->mapRectToScene(label->boundingRect())));
                QTest::keyClick(f.window, Qt::Key_Escape);
                QTRY_VERIFY(!label->isVisible());
            }
        } else if (indexKind == "file" || indexKind == "absent") {
            QTRY_COMPARE(cleared.size(), 1);
            QTRY_VERIFY(!Privacy::instance().desktopAllowsRecents());
            QCOMPARE(bool(g_settings_get_boolean(desktop, "remember-recent-files")), xdgShadow);
            QTRY_VERIFY(!QFileInfo::exists(xbel));
            auto expected = before;
            expected.insert("showRecents", false);
            QCOMPARE(options(), expected);
            QVERIFY(!Privacy::recentsAllowed());
            QCOMPARE(failed.size(), 0);
        } else {
            QTRY_COMPARE(failed.size(), 1);
            QCOMPARE(cleared.size(), 0);
            QVERIFY(QFileInfo::exists(xbel));
            QCOMPARE(QFileInfo(xbel).isSymLink(), indexKind == "symlink");
            QCOMPARE(QFileInfo(xbel).isDir(), indexKind == "directory");
            QCOMPARE(bool(g_settings_get_boolean(desktop, "remember-recent-files")), recording);
            QCOMPARE(options(), before);
            if (locked)
                QCOMPARE(contents(xbel), history);
        }
        QCOMPARE(contents(file), QByteArray("document"));
    }

    void failedPrivacySaveDoesNotFlipTheCheckbox()
    {
        QTemporaryDir home;
        QVERIFY(home.isValid());
        const QString configDir = QFileInfo(optionsFile()).absolutePath();
        const auto before = contents(optionsFile());
        const auto mode = QFile::permissions(configDir);
        QVERIFY(QFile::setPermissions(configDir, QFileDevice::ReadOwner | QFileDevice::ExeOwner));
        const auto restoreMode = qScopeGuard([&] { QFile::setPermissions(configDir, mode); });
        QTemporaryFile probe(configDir + "/write-probe-XXXXXX");
        if (probe.open())
            QSKIP("This user can write to the read-only fixture");

        FolioWindowFixture f(home.path(), home.path(), "list", QSize(875, 600), 0);
        QVERIFY(f.ready);
        auto *buttons = findViewButtons(f.sidebar);
        QVERIFY(buttons);
        auto *button = findChildProp(buttons, "glyph", "privacy");
        QVERIFY(button);
        auto *menu = buttons->findChild<QObject *>("privacyMenu");
        QVERIFY(menu);
        QSignalSpy failed(&Privacy::instance(), &Privacy::failed);
        clickItem(f.window, button);
        QTRY_VERIFY(menu->property("opened").toBool());
        auto *entry = menuItemAt(menu, 0);
        QVERIFY(entry);
        QVERIFY(entry->property("checked").toBool());
        clickMenuItem(f.window, menu, 0);
        QTRY_COMPARE(failed.size(), 1);
        QVERIFY(Privacy::instance().showRecents());
        clickItem(f.window, button);
        QTRY_VERIFY(menu->property("opened").toBool());
        QVERIFY(entry->property("checked").toBool());
        QCOMPARE(contents(optionsFile()), before);
    }

    void privacyWriterCannotOutgrowItsReader()
    {
        auto &privacy = Privacy::instance();
        const QByteArray original = contents(optionsFile());
        const auto restore = qScopeGuard([&] { write(optionsFile(), original); });
        QJsonObject opts{{"cacheThumbnails", true}, {"rememberActivity", false}, {"extra", QString()}};
        const auto compact = [&] { return QJsonDocument(opts).toJson(QJsonDocument::Compact); };
        opts.insert("extra", QString(8191 - compact().size(), u'x'));
        write(optionsFile(), compact());
        QTRY_VERIFY(!privacy.rememberActivity());
        QVERIFY(privacy.showRecents() && privacy.cacheThumbnails() && privacy.loadPlugins());

        QSignalSpy errors(&privacy, &Privacy::failed);
        privacy.setCacheThumbnails(false); // One extra byte fits exactly.
        QCOMPARE(errors.size(), 0);
        const QByteArray atLimit = contents(optionsFile());
        QCOMPARE(atLimit.size(), 8192);
        QVERIFY(privacy.showRecents() && !privacy.cacheThumbnails());

        privacy.setShowRecents(false); // Inserting a key no longer fits.
        QCOMPARE(errors.size(), 1);
        QCOMPARE(contents(optionsFile()), atLimit);
        QVERIFY(privacy.showRecents() && !privacy.cacheThumbnails() && privacy.loadPlugins());
        QVERIFY(!privacy.rememberActivity());
    }

    void desktopPolicyCanHideRecentsWithoutChangingTheFolioPreference()
    {
        auto *source = g_settings_schema_source_get_default();
        auto *schema = source ? g_settings_schema_source_lookup(source, "org.gnome.desktop.privacy", TRUE) : nullptr;
        if (!schema)
            QSKIP("The optional GNOME desktop privacy schema isn't installed");
        const auto releaseSchema = qScopeGuard([&] { g_settings_schema_unref(schema); });
        if (!g_settings_schema_has_key(schema, "remember-recent-files"))
            QSKIP("The desktop privacy schema doesn't have remember-recent-files");
        QCOMPARE(qgetenv("GSETTINGS_BACKEND"), QByteArray("memory"));
        auto *desktop = g_settings_new_full(schema, nullptr, nullptr);
        const auto restoreDesktop = qScopeGuard([&] {
            g_settings_reset(desktop, "remember-recent-files");
            g_object_unref(desktop);
        });

        QTemporaryDir home;
        QVERIFY(home.isValid());
        const auto data = dataHomeAt(home.path());
        const QString file = home.filePath("document.txt");
        write(file, "document");
        write(FolderModel::recentFile(), recentBookmark(file));
        FolderModel model;
        model.setPath(FolderModel::recentPath());
        QTRY_COMPARE(model.count(), 1);

        // Leave a completed result queued for delivery when the policy changes.
        model.reload();
        QVERIFY(FolderModel::listingPool().waitForDone(1000));
        QVERIFY(g_settings_set_boolean(desktop, "remember-recent-files", FALSE));
        QTRY_COMPARE_WITH_TIMEOUT(model.count(), 0, 1000);
        QVERIFY(FolderModel::listRecent(FolderModel::recentFile(), false).isEmpty());
        QVERIFY(options().value("showRecents").toBool());
        QVERIFY(g_settings_set_boolean(desktop, "remember-recent-files", TRUE));
        QTRY_COMPARE(model.count(), 1);

        writeOption("showRecents", false);
        QTRY_COMPARE(model.count(), 0);
        QVERIFY(g_settings_set_boolean(desktop, "remember-recent-files", FALSE));
        QVERIFY(g_settings_set_boolean(desktop, "remember-recent-files", TRUE));
        QVERIFY(FolderModel::listRecent(FolderModel::recentFile(), false).isEmpty());
        writeOption("showRecents", true);
        QTRY_COMPARE(model.count(), 1);
    }

    void recentsDoNotExposeEntriesOtherAppsMarkedPrivate()
    {
        QTemporaryDir home;
        QVERIFY(home.isValid());
        const QString visible = home.filePath("public.txt"), hidden = home.filePath("private.txt");
        write(visible, "public");
        write(hidden, "private");
        const QString xbel = home.filePath("recently-used.xbel");
        auto *bookmarks = g_bookmark_file_new();
        const auto freeBookmarks = qScopeGuard([&] { g_bookmark_file_free(bookmarks); });
        for (const QString &file : {visible, hidden}) {
            const QByteArray uri = QUrl::fromLocalFile(file).toEncoded();
            g_bookmark_file_add_application(bookmarks, uri.constData(), "Other App", "other-app %u");
            g_bookmark_file_set_is_private(bookmarks, uri.constData(), file == hidden);
        }
        QVERIFY(g_bookmark_file_to_file(bookmarks, QFile::encodeName(xbel).constData(), nullptr));
        const QByteArray original = contents(xbel);
        QVERIFY(original.contains(":private"));
        const auto entries = FolderModel::listRecent(xbel, true);
        QCOMPARE(entries.size(), 1);
        QCOMPARE(entries.first().path, visible);
        QCOMPARE(contents(xbel), original);
    }

    void chooserPrivacyMenuFitsAtFullTextScale()
    {
        QTemporaryDir home;
        QVERIFY(home.isValid());
        write(home.filePath("file.txt"), "file");
        QVERIFY(QDir(slotConfig->path()).mkpath("omarchy"));
        const QString config = slotConfig->filePath("omarchy/shell.toml");
        write(config, "[font]\nbase-size = 24\n");
        FolioWindowFixture f(home.path(), home.path(), "list", QSize(875, 600), 1);
        QVERIFY(f.ready);
        f.theme.followSystemFont();
        QCOMPARE(f.theme.textScale(), 2.0);

        ChooserRequest request;
        request.title = "Open a file";
        request.folder = home.path();
        request.filters = {{"All files", {{0, "*"}}}, {"Text files", {{0, "*.txt"}}}};
        request.filter = 0;
        ChooserDialog dialog(request, ":1.1", [](uint, const QVariantMap &) {});
        Backend *backend = f.windows->open(request.folder, {}, &dialog);
        QVERIFY(backend);
        auto *window = qobject_cast<QQuickWindow *>(QGuiApplication::topLevelWindows().last());
        QVERIFY(window && window != f.window);
        const auto closeChooser = qScopeGuard([&] {
            window->close();
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        });
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowFocused(window));
        QTRY_VERIFY(window->property("settled").toBool());
        const auto sidebar = findVisibleItem(window->contentItem(), [](QQuickItem *item) {
            return item->metaObject()->indexOfMethod("focusSidebar()") >= 0;
        });
        QVERIFY(sidebar);
        auto *buttons = findViewButtons(sidebar);
        QVERIFY(buttons);
        auto *button = findChildProp(buttons, "glyph", "privacy");
        auto *filter = findChildProp(buttons, "glyph", "filter");
        QVERIFY(button && filter && filter->isVisible());
        QVERIFY(sidebar->boundingRect().contains(button->mapRectToItem(sidebar, button->boundingRect())));
        auto *menu = buttons->findChild<QObject *>("privacyMenu");
        QVERIFY(menu);
        QTest::keyClick(window, Qt::Key_Comma, Qt::ControlModifier);
        QTRY_VERIFY(menu->property("opened").toBool());
        const auto *bg = menu->property("background").value<QQuickItem *>();
        QVERIFY(bg);
        const QRectF bounds = bg->mapRectToScene(bg->boundingRect());
        QVERIFY(QRectF(0, 0, window->width(), window->height()).contains(bounds));
        QVERIFY(bounds.bottom() <= button->mapToScene(QPointF(0, 0)).y() + 1);
        QCOMPARE(menu->property("count").toInt(), 5);
        for (int i = 0; i < 4; ++i) {
            auto *row = menuItemAt(menu, i);
            QVERIFY(row && row->isVisible() && row->isEnabled());
            QVERIFY(row->property("checked").toBool());
        }
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!menu->property("opened").toBool());
        QVERIFY(window->isVisible());
    }

    void turningOffDiskCachesKeepsPreviewsWithoutUsingOldThumbnails()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString file = dir.filePath("picture.png");
        const QString privateFile = dir.filePath("private.png");
        QImage image(512, 512, QImage::Format_RGB32);
        image.fill(Qt::red);
        QVERIFY(image.save(file));
        QVERIFY(image.save(privateFile));
        const QString cache = dir.filePath("cache/thumbnails");
        Thumbnails thumbnails(cache, {dir.filePath("no-thumbnailers")});
        const QString normal = cache + "/normal/" + Thumbnails::cacheKey(file);
        const QString stem = Thumbnails::cacheKey(file).chopped(4);
        const QString sharp = dir.filePath("cache/folio/sharp/256/" + stem + ".jpg");
        QVERIFY(!thumbnails.load(file, "image/png", 128).isNull());
        thumbnails.keep(image, file, 256, QFileInfo(file).lastModified());
        const QByteArray oldNormal = contents(normal), oldSharp = contents(sharp);
        QVERIFY(!oldNormal.isEmpty());
        QVERIFY(!oldSharp.isEmpty());
        // An independent instance has not decoded any of the sharper pixels.
        Thumbnails second(cache, {dir.filePath("no-thumbnailers")});
        QVERIFY(!second.cached(file).isNull());

        writeOption("cacheThumbnails", false);
        const auto restoreCache = qScopeGuard([&] { writeOption("cacheThumbnails", true); });
        QTRY_VERIFY_WITH_TIMEOUT(second.cached(file).isNull(), 1000);
        QVERIFY(second.sharpCached(file, 256).isNull());
        QImage cached;
        QCOMPARE(second.loadCached(file, 128, &cached), Thumbnails::CacheLookup::Miss);
        QVERIFY(cached.isNull());
        QVERIFY(!second.load(privateFile, "image/png", 128).isNull());
        second.keep(image, privateFile, 256, QFileInfo(privateFile).lastModified());
        second.rememberFailure(privateFile, QFileInfo(privateFile).lastModified());
        const QString privateKey = Thumbnails::cacheKey(privateFile);
        QVERIFY(!QFile::exists(cache + "/normal/" + privateKey));
        QVERIFY(!QFile::exists(dir.filePath("cache/folio/sharp/256/" + privateKey.chopped(4) + ".jpg")));
        QVERIFY(!QFile::exists(cache + "/fail/folio/" + privateKey));
        QCOMPARE(contents(normal), oldNormal);
        QCOMPARE(contents(sharp), oldSharp);

        writeOption("cacheThumbnails", true);
        QTRY_VERIFY(!second.cached(file).isNull());
        QVERIFY(!second.sharpCached(file, 256).isNull());
    }

    void sharpFallbackCannotPersistARequestFromBeforeThePrivacyChange()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString clip = dir.filePath("clip.mp4"), frame = dir.filePath("frame.png");
        write(clip, "not decoded by Qt's image reader");
        QImage sample(16, 16, QImage::Format_RGB32);
        sample.fill(Qt::green);
        QVERIFY(sample.save(frame));
        write(dir.filePath("demo.thumbnailer"), "[Thumbnailer Entry]\nExec=/bin/cp \"" + frame.toUtf8()
              + "\" %o\nMimeType=video/mp4;\n");
        const QString cache = dir.filePath("thumbnails");
        Thumbnails thumbnails(cache, {dir.path()});
        auto &privacy = Privacy::instance();
        int checks = 0;
        bool fresh = false;
        QDateTime modified;
        const auto image = thumbnails.sharp(clip, "video/mp4", 256, &fresh, &modified, [&] {
            if (++checks == 2) {
                // Change the policy before sharp's fallback hands the same
                // request to the normal thumbnail path.
                privacy.setCacheThumbnails(false);
                privacy.setCacheThumbnails(true);
            }
            return false;
        });
        QVERIFY(!image.isNull());
        QVERIFY(checks > 2);
        const QString target = cache + "/xx-large/" + Thumbnails::cacheKey(clip);
        QVERIFY(!QFile::exists(target));
        QVERIFY(!thumbnails.load(clip, "video/mp4", 1024).isNull());
        QVERIFY(QFile::exists(target));
    }

    void queuedCacheResultsCannotSurviveOptOut_data()
    {
        QTest::addColumn<QString>("prefix");
        QTest::newRow("tile") << QString("128/1/image%2Fpng/");
        QTest::newRow("standalone") << QString("cached/128/128/1/");
        QTest::newRow("sharp") << QString("sharp/256/1/image%2Fpng/");
    }

    void queuedCacheResultsCannotSurviveOptOut()
    {
        QFETCH(QString, prefix);
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString file = dir.filePath("picture.png");
        QImage image(256, 256, QImage::Format_ARGB32);
        image.fill(Qt::red);
        QVERIFY(image.save(file));
        auto &privacy = Privacy::instance();
        QVERIFY(privacy.cacheThumbnails());
        const auto restore = qScopeGuard([&] { privacy.setCacheThumbnails(true); });
        Thumbnails thumbnails(dir.filePath("cache/thumbnails"), {dir.filePath("none")});
        image.fill(Qt::blue);
        const auto modified = QFileInfo(file).lastModified();
        thumbnails.remember(image.scaled(128, 128), file, 128, modified, Privacy::thumbnailCacheRevision());
        thumbnails.keep(image, file, 256, modified);

        // The provider drains its threads before the responses are deleted.
        std::unique_ptr<QQuickImageResponse> control, queued, next;
        ThumbnailProvider provider(&thumbnails);
        const auto id = prefix + QString::fromLatin1(QUrl::toPercentEncoding(file));
        const auto pixels = [](QQuickImageResponse *response) {
            const std::unique_ptr<QQuickTextureFactory> factory(response->textureFactory());
            return factory ? factory->image() : QImage();
        };
        control.reset(provider.requestImageResponse(id, {}));
        QSignalSpy controlDone(control.get(), &QQuickImageResponse::finished);
        QTRY_COMPARE(controlDone.size(), 1);
        const auto hit = pixels(control.get());
        QVERIFY(!hit.isNull());
        QCOMPARE(hit.pixelColor(0, 0), QColor(Qt::blue));

        queued.reset(provider.requestImageResponse(id, {}));
        QSignalSpy done(queued.get(), &QQuickImageResponse::finished);
        QVERIFY(provider.m_cachePool.waitForDone(2000));
        QCOMPARE(done.size(), 0); // the worker is done, delivery is still queued
        privacy.setCacheThumbnails(false);
        QVERIFY(!privacy.cacheThumbnails() && !privacy.finishingCache());
        QTRY_COMPARE(done.size(), 1);
        QVERIFY(pixels(queued.get()).isNull());

        next.reset(provider.requestImageResponse(id, {}));
        QSignalSpy nextDone(next.get(), &QQuickImageResponse::finished);
        QTRY_COMPARE(nextDone.size(), 1);
        const auto uncached = pixels(next.get());
        if (prefix.startsWith("cached/")) {
            QVERIFY(uncached.isNull()); // the full source image is a separate request
        } else {
            QVERIFY(!uncached.isNull());
            QCOMPARE(uncached.pixelColor(0, 0), QColor(Qt::red));
        }
    }

    void optOutRestartsAThumbnailSuppressedByAFailureMarker()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString file = dir.filePath("picture.png");
        QImage image(16, 16, QImage::Format_RGB32);
        image.fill(Qt::red);
        QVERIFY(image.save(file));
        auto &privacy = Privacy::instance();
        QVERIFY(privacy.cacheThumbnails());
        const auto restore = qScopeGuard([&] { privacy.setCacheThumbnails(true); });
        const QString cache = dir.filePath("thumbnails");
        Thumbnails thumbnails(cache, {dir.filePath("none")});
        thumbnails.rememberFailure(file, QFileInfo(file).lastModified());
        const QString marker = cache + "/fail/folio/" + Thumbnails::cacheKey(file);
        const QByteArray original = contents(marker);
        QVERIFY(!original.isEmpty());

        QQmlEngine engine;
        engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));
        QQmlComponent probe(&engine);
        probe.setData("import QtQuick\nimport \"Format.js\" as Format\n"
                      "Image { required property string path; asynchronous: true\n"
                      "  readonly property bool shown: status === Image.Ready\n"
                      "  readonly property bool denied: status === Image.Error\n"
                      "  source: Format.thumb(path, \"image/png\", 128) }",
                      QUrl("qrc:/FolioUI/PrivacyThumbnailProbe.qml"));
        const std::unique_ptr<QObject> item(probe.createWithInitialProperties({{"path", file}}));
        QVERIFY2(item, qPrintable(probe.errorString()));
        QTRY_VERIFY(item->property("denied").toBool());
        privacy.setCacheThumbnails(false);
        QTRY_VERIFY_WITH_TIMEOUT(item->property("shown").toBool(), 1500);
        QCOMPARE(contents(marker), original);
        QVERIFY(!QFile::exists(cache + "/normal/" + Thumbnails::cacheKey(file)));
    }

    void privacyStopsNewDiskWorkWhileEarlierWorkFinishes_data()
    {
        QTest::addColumn<bool>("recents");
        QTest::newRow("recent-index") << true;
        QTest::newRow("thumbnail-cache") << false;
    }

    void privacyStopsNewDiskWorkWhileEarlierWorkFinishes()
    {
        QFETCH(bool, recents);
        auto &privacy = Privacy::instance();
        const auto revision = recents ? Privacy::recentsRevision : Privacy::thumbnailCacheRevision;
        const auto access = recents ? Privacy::accessRecents : Privacy::accessThumbnailCache;
        const auto finishing = recents ? &Privacy::finishingRecents : &Privacy::finishingCache;
        const auto setAllowed = recents ? &Privacy::setShowRecents : &Privacy::setCacheThumbnails;
        const auto restore = qScopeGuard([&] { (privacy.*setAllowed)(true); });
        const quint64 before = revision();

        QSemaphore entered, release;
        auto worker = QtConcurrent::run([&] {
            return access(before, [&] {
                entered.release();
                return release.tryAcquire(1, 5000);
            });
        });
        const auto join = qScopeGuard([&] { release.release(); worker.waitForFinished(); });
        QVERIFY(entered.tryAcquire(1, 1000));

        (privacy.*setAllowed)(false);
        // The UI returns promptly, but doesn't report a completed opt-out
        // while an admitted open or commit can still finish on the worker.
        QVERIFY((privacy.*finishing)());
        QVERIFY(!worker.isFinished());
        QVERIFY(!access(before, [] { return true; }));
        QVERIFY(!access(revision(), [] { return true; }));

        release.release();
        QTRY_VERIFY(!((privacy.*finishing)()));
        QVERIFY(worker.result());
        QVERIFY(!access(revision(), [] { return true; }));
        (privacy.*setAllowed)(true);
        QVERIFY(!access(before, [] { return true; }));
        QVERIFY(access(revision(), [] { return true; }));
    }

    void privateSortChoicesAndPluginItemsAreNotRemembered()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString first = dir.filePath("first"), second = dir.filePath("second");
        QVERIFY(QDir().mkpath(first));
        QVERIFY(QDir().mkpath(second));
        const QString conf = slotConfig->filePath("folio.conf");
        writeDemoPlugin(dir.filePath("plugins"));
        Plugins plugins("en", {dir.filePath("plugins")}, conf);
        QTRY_VERIFY(plugins.hasView("plugin:demo"));
        plugins.remember("plugin:demo/one");
        QCOMPARE(openedRows(plugins), 1);

        Backend backend(dir.path());
        backend.navigate(first);
        backend.chooseSort("size");
        QCOMPARE(Backend::sortFor(first), QString("size"));
        QSettings(conf, QSettings::IniFormat).sync();
        const QByteArray saved = contents(conf);
        QVERIFY(!saved.isEmpty());

        writeOption("rememberActivity", false);
        const auto restoreActivity = qScopeGuard([&] { writeOption("rememberActivity", true); });
        QTRY_COMPARE_WITH_TIMEOUT(Backend::sortFor(first), QString("name"), 1000);
        QCOMPARE(openedRows(plugins), 0);
        QVERIFY(plugins.hasView("plugin:demo"));
        backend.navigate(second);
        backend.chooseSort("modified");
        QCOMPARE(backend.folder()->sortMode(), QString("modified"));
        plugins.remember("plugin:demo/two");
        plugins.forget("demo", "one");
        QSettings(conf, QSettings::IniFormat).sync();
        QCOMPARE(contents(conf), saved);
        QCOMPARE(openedRows(plugins), 0);

        writeOption("rememberActivity", true);
        QTRY_COMPARE(Backend::sortFor(first), QString("size"));
        QCOMPARE(Backend::sortFor(second), QString("name"));
        QCOMPARE(openedRows(plugins), 1);
        QCOMPARE(plugins.opened("demo"), QStringList{"one"});
    }

    void disabledPluginLoadingDoesNotPollEvenOnRefresh()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString marker = dir.filePath("demo/polled");
        const QString conf = slotConfig->filePath("folio.conf");
        writeDemoPlugin(dir.path());
        writeOption("loadPlugins", false);
        const auto restorePlugins = qScopeGuard([&] { writeOption("loadPlugins", true); });
        auto &privacy = Privacy::instance();
        QTRY_VERIFY(!privacy.loadPlugins());
        const bool atLaunch = privacy.loadPlugins();
        // Re-enabling while the chooser service has no windows doesn't
        // change what its lazily created session is allowed to load.
        writeOption("loadPlugins", true);
        QTRY_VERIFY(privacy.loadPlugins());
        {
            Plugins disabled("en", {dir.path()}, conf, nullptr, atLaunch);
            disabled.refresh();
            disabled.setLanguage("de");
            QTest::qWait(300); // Give a manifest and its trivial poll time to run.
            QVERIFY(!QFile::exists(marker));
            QVERIFY(disabled.views().isEmpty());
            QVERIFY(disabled.sections().isEmpty());
        }
        Plugins enabled("en", {dir.path()}, conf);
        QTRY_VERIFY(enabled.hasView("plugin:demo"));
        QTRY_VERIFY(QFile::exists(marker));
    }
};

QTEST_MAIN(PrivacyTests)
#include "test_privacy.moc"

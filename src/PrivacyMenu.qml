import QtQuick
import QtQuick.Controls
import Folio 1.0

FolioMenu {
    id: privacy
    closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutsideParent
    signal clearRecentsRequested()

    FolioMenuItem {
        text: Privacy.finishingRecents ? qsTr("Finishing Recents…")
            : Privacy.desktopAllowsRecents ? qsTr("Show recent files") : qsTr("Recents disabled by desktop settings")
        tip: qsTr("Show the desktop's recent files in Files without changing its history.")
        enabled: Privacy.desktopAllowsRecents && !Privacy.finishingRecents
        checkable: true
        checked: Privacy.desktopAllowsRecents && Privacy.showRecents
        onTriggered: Privacy.showRecents = !Privacy.showRecents
    }
    FolioMenuItem {
        text: Privacy.finishingCache ? qsTr("Finishing cache work…") : qsTr("Cache previews on disk")
        tip: qsTr("Reuse and save thumbnails and previews. Turning this off leaves existing caches alone.")
        enabled: !Privacy.finishingCache
        checkable: true
        checked: Privacy.cacheThumbnails
        onTriggered: Privacy.cacheThumbnails = !Privacy.cacheThumbnails
    }
    FolioMenuItem {
        text: qsTr("Remember sorts and plugin history")
        tip: qsTr("Remember folder sort orders and recently opened plugin items between launches.")
        checkable: true
        checked: Privacy.rememberActivity
        onTriggered: Privacy.rememberActivity = !Privacy.rememberActivity
    }
    FolioMenuItem {
        text: qsTr("Load plugins (next launch)")
        tip: qsTr("Allow plugin commands, including background updates, in new Files and file chooser processes.")
        checkable: true
        checked: Privacy.loadPlugins
        onTriggered: Privacy.loadPlugins = !Privacy.loadPlugins
    }
    FolioMenuItem {
        text: qsTr("Clear Recents and stop recording…")
        enabled: Privacy.canClearRecents
        onTriggered: privacy.clearRecentsRequested()
    }
}

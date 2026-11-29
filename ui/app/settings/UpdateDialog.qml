import QtQuick
import Cirrus.Theme
import Cirrus.Controls
import Cirrus.Presentation

// What the newer release brings and which file to get for this copy; the release page
// opens in the browser (docs/tasks/update-check.md §4, §6). The Windows installed copy
// downloads the installer instead (§9): the about settings and a snackbar follow it.
Dialog {
    reading: true
    glyph: Symbols.download
    title: App.updates.title
    supportingText: App.updates.notes
    acceptText: App.updates.canInstall
                ? (App.updates.download === UpdateCheck.Downloaded ? qsTr("安装并重启")
                   : App.updates.download === UpdateCheck.Downloading ? qsTr("正在下载…")
                   : qsTr("下载并安装"))
                : qsTr("查看发布页")
    acceptEnabled: App.updates.download !== UpdateCheck.Downloading
    rejectText: qsTr("稍后")
    onAccepted: {
        if (!App.updates.canInstall)
            App.updates.openRelease();
        else if (App.updates.download === UpdateCheck.Downloaded)
            App.updates.installUpdate();
        else
            App.updates.downloadInstaller();
    }

    SelectableText {
        width: parent.width
        text: {
            const published = App.format.date(App.updates.publishedAt);
            const hint = App.updates.installHint;
            return published !== "" ? qsTr("%1发布 · %2").arg(published).arg(hint) : hint;
        }
        color: ColorScope.scheme.onSurfaceVariant
        font: Theme.type.bodyMedium.font
    }
}

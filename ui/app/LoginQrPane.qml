pragma ComponentBehavior: Bound
import QtQuick
import Cirrus.Theme
import Cirrus.Controls
import Cirrus.Presentation

// Shared by both providers: rendering, status, refresh and spacing stay identical.
Column {
    id: pane

    required property bool active
    required property int phase
    required property string qrImage
    required property string scanText
    property bool busy: false
    property bool signedIn: false
    property string errorText: ""
    signal refreshRequested

    width: 264
    spacing: 16

    Rectangle {
        anchors.horizontalCenter: parent.horizontalCenter
        width: 216
        height: 216
        radius: Theme.shape.large
        color: "white"

        Image {
            anchors.centerIn: parent
            width: 184
            height: 184
            source: pane.active ? pane.qrImage : ""
            sourceSize: Qt.size(184, 184)
            smooth: false
            cache: false
            opacity: pane.phase === Account.WaitingForScan ? 1 : 0.15
        }
        LoadingIndicator {
            anchors.centerIn: parent
            visible: pane.busy || pane.phase === Account.NoQr
                     || pane.phase === Account.WaitingForConfirmation
                     || pane.phase === Account.Confirming
            color: Theme.color.primary
        }
        Button {
            anchors.centerIn: parent
            visible: !pane.busy && (pane.phase === Account.QrExpired
                                   || pane.phase === Account.QrFailed)
            variant: Md.Filled
            glyph: Symbols.refresh
            text: qsTr("刷新二维码")
            onClicked: pane.refreshRequested()
        }
    }

    Text {
        width: parent.width
        horizontalAlignment: Text.AlignHCenter
        wrapMode: Text.Wrap
        text: {
            if (pane.busy)
                return qsTr("正在登录……");
            switch (pane.phase) {
            case Account.WaitingForScan:
                return pane.scanText;
            case Account.WaitingForConfirmation:
                return qsTr("已扫码，请在手机上确认");
            case Account.Confirming:
                return qsTr("正在登录……");
            case Account.QrExpired:
                return qsTr("二维码已过期");
            case Account.QrFailed:
                return pane.errorText || qsTr("登录失败，请刷新二维码");
            default:
                return pane.signedIn ? qsTr("已登录") : qsTr("正在获取二维码……");
            }
        }
        color: pane.phase === Account.QrFailed && !pane.busy
               ? Theme.color.error : Theme.color.onSurface
        font: Theme.type.bodyLarge.font
    }
}

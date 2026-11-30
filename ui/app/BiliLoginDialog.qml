pragma ComponentBehavior: Bound
import QtQuick
import Cirrus.Theme
import Cirrus.Controls
import Cirrus.Presentation

Dialog {
    id: dialog

    readonly property bool byCookie: tabs.currentIndex === 1
    readonly property bool checking: App.player.biliStatus === 2
    property bool submittingCookie: false
    property bool loginOpen: false

    width: Math.min(440, parent ? parent.width - 48 : 440)
    title: qsTr("登录 Bilibili")

    function submitCookie(): void {
        if (checking || cookieInput.text.trim().length === 0)
            return;
        submittingCookie = true;
        App.player.saveBiliCookie(cookieInput.text);
        cookieInput.clear();
    }

    onOpened: {
        loginOpen = true;
        submittingCookie = false;
        cookieInput.clear();
        if (tabs.currentIndex !== 0)
            tabs.currentIndex = 0;
        else
            App.player.beginBiliQrLogin();
    }
    onAboutToHide: {
        loginOpen = false;
        App.player.cancelBiliQrLogin();
        cookieInput.clear();
        submittingCookie = false;
    }

    Connections {
        target: App.player
        function onBiliAccountChanged() {
            if (dialog.loginOpen && App.player.biliStatus === 1 && App.player.biliSignedIn)
                dialog.close();
        }
    }

    Column {
        width: parent.width
        spacing: 24

        TabBar {
            id: tabs
            width: parent.width
            enabled: !dialog.checking
            onCurrentIndexChanged: {
                dialog.submittingCookie = false;
                cookieInput.clear();
                if (!dialog.loginOpen)
                    return;
                if (dialog.byCookie)
                    App.player.cancelBiliQrLogin();
                else
                    App.player.beginBiliQrLogin();
            }
            TabButton { text: qsTr("扫码登录") }
            TabButton { text: qsTr("粘贴 Cookie") }
        }

        LoginQrPane {
            width: parent.width
            visible: !dialog.byCookie
            active: dialog.loginOpen && visible
            phase: App.player.biliQrPhase
            qrImage: App.player.biliQrImage
            scanText: qsTr("用手机上的 Bilibili App 扫码")
            errorText: App.player.biliQrError
            signedIn: App.player.biliSignedIn
            onRefreshRequested: App.player.beginBiliQrLogin()
        }

        Column {
            width: parent.width
            spacing: 16
            visible: dialog.byCookie

            Text {
                width: parent.width
                wrapMode: Text.Wrap
                text: qsTr("Cookie 等同登录凭证，请勿分享。只保存在系统密钥环，不保存到普通设置。")
                font: Theme.type.bodyMedium.font
                color: Theme.color.onSurfaceVariant
            }
            TextField {
                id: cookieInput
                width: parent.width
                variant: Md.Outlined
                gapColor: Theme.color.surfaceContainerHigh
                label: qsTr("Cookie")
                echoMode: TextInput.Password
                maximumLength: 16384
                enabled: !dialog.checking
                onAccepted: dialog.submitCookie()
                onTextEdited: dialog.submittingCookie = false
            }
            Text {
                width: parent.width
                visible: dialog.submittingCookie
                wrapMode: Text.Wrap
                text: {
                    switch (App.player.biliStatus) {
                    case 2: return qsTr("正在校验并保存……");
                    case 3: return qsTr("Cookie 格式无效");
                    case 5: return qsTr("无法保存登录凭据，请检查系统密钥环");
                    case 6: return qsTr("Cookie 已失效或未登录");
                    default: return qsTr("无法完成凭证校验，请重试");
                    }
                }
                font: Theme.type.bodyMedium.font
                color: dialog.checking ? Theme.color.onSurfaceVariant : Theme.color.error
            }
        }
    }

    buttons: [
        Button {
            variant: Md.Text
            text: qsTr("取消")
            onClicked: dialog.reject()
        },
        Button {
            visible: dialog.byCookie
            variant: Md.Filled
            enabled: !dialog.checking && cookieInput.text.trim().length > 0
            text: dialog.checking ? qsTr("正在保存") : qsTr("校验并保存")
            onClicked: dialog.submitCookie()
        }
    ]
}

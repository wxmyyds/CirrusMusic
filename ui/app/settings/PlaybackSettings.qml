import QtQuick
import Cirrus.Theme
import Cirrus.Presentation
import Cirrus.Controls

// Playback. The output device comes with the backend (docs/ui/pages/settings.md §1).
SettingsGroup {
    title: qsTr("播放")
    glyph: Symbols.graphic_eq
    hue: "pink"

    // Both sources' quality menus: the backend's AudioQuality (0–3).
    readonly property var qualityOptions: [{
            value: 0,
            text: qsTr("标准"),
            description: qsTr("128 kbps")
        }, {
            value: 1,
            text: qsTr("极高"),
            description: qsTr("320 kbps")
        }, {
            value: 2,
            text: qsTr("无损"),
            description: qsTr("FLAC，通常需要会员")
        }, {
            value: 3,
            text: qsTr("Hi-Res"),
            description: qsTr("高解析度 FLAC，通常需要会员")
        }]

    SwitchSetting {
        text: qsTr("允许 Bilibili 音源")
        supportingText: qsTr("仅网易云明确受限或仅提供试听时使用；失败不切换音源\n字幕缺失时使用网易云歌词")
        value: App.settings.biliFallback
        onSwitched: value => App.settings.biliFallback = value
    }

    MenuSetting {
        text: qsTr("网易云音乐音质")
        supportingText: qsTr("网易云在线播放的音质；没有这一档时用最接近的")
        options: qualityOptions
        value: App.settings.audioQuality
        onChosen: value => App.settings.audioQuality = value
    }
    MenuSetting {
        text: qsTr("Bilibili 音质")
        supportingText: qsTr("Bilibili 音源的音质；与网易云音质互不影响，没有这一档时用最接近的")
        options: qualityOptions
        value: App.settings.biliQuality
        onChosen: value => App.settings.biliQuality = value
    }
    ChoiceSetting {
        text: qsTr("歌曲衔接")
        supportingText: qsTr("一首歌怎样接到下一首")
        // The backend's TransitionMode.
        options: [{
                value: 0,
                text: qsTr("智能混音")
            }, {
                value: 1,
                text: qsTr("淡入淡出")
            }, {
                value: 2,
                text: qsTr("无缝")
            }]
        value: App.settings.trackTransition
        onChosen: value => App.settings.trackTransition = value
    }
    SliderSetting {
        visible: App.settings.trackTransition === 1
        text: qsTr("淡入淡出时长")
        from: 1
        to: 12
        stepSize: 1
        format: value => qsTr("%1 秒").arg(Math.round(value))
        value: App.settings.crossfadeSeconds
        onMoved: value => App.settings.crossfadeSeconds = value
    }
    SwitchSetting {
        text: qsTr("音量均衡")
        supportingText: qsTr("每首歌听起来差不多响")
        value: App.settings.normalizeVolume
        onSwitched: value => App.settings.normalizeVolume = value
    }
    SwitchSetting {
        text: qsTr("自动跳过无法播放的歌曲")
        supportingText: qsTr("接着播放队列里的下一首；连续 10 首都无法播放时停下")
        value: App.settings.skipUnplayable
        onSwitched: value => App.settings.skipUnplayable = value
    }
    SwitchSetting {
        text: qsTr("启动时继续播放")
        supportingText: qsTr("打开应用后接着播上次的歌")
        value: App.settings.resumeOnStart
        onSwitched: value => App.settings.resumeOnStart = value
    }
    SwitchSetting {
        text: qsTr("播放时不锁屏、不熄屏")
        supportingText: qsTr("正在播放时，系统不会因为闲置而锁屏或关闭屏幕")
        value: App.settings.keepAwake
        onSwitched: value => App.settings.keepAwake = value
    }
}

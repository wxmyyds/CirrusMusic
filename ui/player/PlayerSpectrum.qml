pragma ComponentBehavior: Bound
import QtQuick
import Cirrus.Theme
import Cirrus.Presentation

// Animate only measured bands. Interpolating their moving values keeps the extra
// bars in sync without running a separate animation for every rectangle.
Item {
    id: root

    required property color tint
    readonly property real stepsPerBand: 4.5
    readonly property real step: width / Math.max(1, bars.count)

    enabled: false
    visible: App.player.spectrumEnabled && App.player.status === Playback.Playing
    Accessible.ignored: true

    component Band: Item {
        id: band
        required property int index
        readonly property real value: motion.value

        Spring {
            id: motion
            target: band.index >= 0 && band.index < App.player.spectrum.length
                    ? App.player.spectrum[band.index] : 0
            spec: Theme.motion.fastEffects
        }
    }

    Repeater {
        id: bands
        model: root.visible ? App.player.spectrum.length : 0
        Band {}
    }

    Repeater {
        id: bars
        model: bands.count > 0 ? Math.round((bands.count - 1) * root.stepsPerBand) + 1 : 0

        Rectangle {
            required property int index
            readonly property real position: index * (bands.count - 1) / Math.max(1, bars.count - 1)
            readonly property Band lower: bands.itemAt(Math.floor(position)) as Band
            readonly property Band upper: bands.itemAt(Math.ceil(position)) as Band
            readonly property real level: lower && upper
                ? Theme.motion.lerp(lower.value, upper.value, position - Math.floor(position)) : 0
            anchors.bottom: parent.bottom
            x: (index + 0.5) * root.step - width / 2
            width: root.step * 0.6
            height: root.height * level
            topLeftRadius: Math.min(width, height) / 2
            topRightRadius: topLeftRadius
            color: root.tint
            opacity: 0.16 + 0.2 * level
        }
    }
}

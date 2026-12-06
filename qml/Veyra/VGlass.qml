import QtQuick

// Neon Coast glass dressing for a page panel (fork): a 1 px top-edge highlight and,
// only while `lit` (focused / active / selected), a faint pink glow baked into the
// top-right corner plus a soft accent ring. Idle panels carry no glow. The panel itself sets `color: Theme.glass` (translucent
// over the app backdrop in Neon Coast, the opaque card token elsewhere) and keeps its
// own 1 px border.
//
// Only Neon Coast creates anything: in every other palette the Loader is inactive, so
// classic, light and dusk draw exactly what they drew before.
//
// No live blur and no MultiEffect: the corner glow is a baked PNG (glass-glow.png,
// tools/qt_probe/make-backdrop-neoncoast.py) that both the software and the GPU scene
// graph draw for the cost of one small image. Never put this on a video cover, a
// Window/Popup root or a dialog: those stay opaque (Theme.glass says why).
//
// Declare it as the panel's FIRST child so its glow sits under the panel's content.
Loader {
    id: glass
    // An accent ring for active, focused or selected panels only.
    property bool lit: false
    // The corner glow while lit; set false for nested panels.
    property bool glow: true
    readonly property real radius: parent && parent.radius !== undefined ? parent.radius : Theme.rCard
    anchors.fill: parent
    active: Theme.neonCoast
    sourceComponent: Item {
        // The glow PNG (200x120) is masked to the top-right 14 px corner (Theme.rCard)
        // only, so it shows on panels at least as large as the PNG: on a shorter one
        // its lower rows would reach the unmasked bottom-right arc.
        Image {
            visible: glass.lit && glass.glow && glass.width >= sourceSize.width
                     && glass.height >= sourceSize.height
            anchors.top: parent.top
            anchors.right: parent.right
            width: Math.min(sourceSize.width, glass.width)
            height: Math.min(sourceSize.height, glass.height)
            fillMode: Image.Pad
            horizontalAlignment: Image.AlignRight
            verticalAlignment: Image.AlignTop
            source: "glass-glow.png"
            smooth: false
        }
        Rectangle {
            // The lit top edge, inset by the corner radius so it meets the border's arcs.
            x: glass.radius
            y: 0
            width: Math.max(0, parent.width - 2 * glass.radius)
            height: 1
            color: Theme.glassHighlight
        }
        Rectangle {
            visible: glass.lit
            anchors.fill: parent
            anchors.margins: -2
            radius: glass.radius + 2
            color: "transparent"
            border.width: 1
            border.color: Theme.accentGlow
        }
        Rectangle {
            visible: glass.lit
            anchors.fill: parent
            anchors.margins: -4
            radius: glass.radius + 4
            color: "transparent"
            border.width: 2
            border.color: Theme.accentSoft
        }
    }
}

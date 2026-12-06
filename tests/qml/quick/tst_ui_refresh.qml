import QtQuick
import QtTest
import Veyra

Item {
    id: root
    width: 960; height: 600

    ClassicIntro {
        id: classicIntro
        anchors.fill: parent
        visible: false
        skipText: "skip"
    }
    LightIntro {
        id: lightIntro
        anchors.fill: parent
        visible: false
        skipText: "skip"
    }
    SignalSpy { id: classicRevealSpy; target: classicIntro; signalName: "revealHome" }
    SignalSpy { id: classicDoneSpy; target: classicIntro; signalName: "finished" }
    SignalSpy { id: lightRevealSpy; target: lightIntro; signalName: "revealHome" }
    SignalSpy { id: lightDoneSpy; target: lightIntro; signalName: "finished" }

    TestCase {
        name: "UiRefreshPalettesAndIntros"
        when: windowShown
        function cleanup() {
            Theme.paletteName = "classic"
            Theme.accentName = "orange"
            Theme.backdropLevel = 1
            classicIntro.visible = false
            lightIntro.visible = false
        }
        function test_default_palette_is_classic() {
            compare(Theme.paletteName, "classic")
            compare(Theme.classic, true)
            compare(Theme.light, false)
            compare(Theme.dusk, false)
            compare(Theme.neonCoast, false)
            compare(Theme.logoImage, "logo.png")
            compare(Theme.backdropImage, "backdrop.png")
        }
        function test_light_palette_tokens_and_contrast() {
            Theme.paletteName = "light"
            compare(Theme.light, true)
            compare(Theme.classic, false)
            compare(Theme.dusk, false)
            compare(Theme.logoImage, "logo-light.png")
            compare(Theme.backdropImage, "backdrop-light.png")
            verify(Theme.card.r > 0.95 && Theme.card.g > 0.95 && Theme.card.b > 0.95)
            verify(Theme.t1.r < 0.2 && Theme.t1.g < 0.2 && Theme.t1.b < 0.2)
            verify(Theme.accentInk.r > 0.95)
            // White accent becomes dark graphite ink in light palette (never white-on-white).
            Theme.accentName = "white"
            verify(Theme.accent.r < 0.2 && Theme.accent.g < 0.2 && Theme.accent.b < 0.25)
            verify(Theme.accentInk.r > 0.95)
        }
        // WCAG 2 contrast of an opaque foreground on an opaque background.
        function luminance(c) {
            const ch = v => v <= 0.04045 ? v / 12.92 : Math.pow((v + 0.055) / 1.055, 2.4)
            return 0.2126 * ch(c.r) + 0.7152 * ch(c.g) + 0.0722 * ch(c.b)
        }
        function contrast(a, b) {
            const la = luminance(a), lb = luminance(b)
            return (Math.max(la, lb) + 0.05) / (Math.min(la, lb) + 0.05)
        }
        // A translucent colour composited over an opaque one.
        function over(fg, bg) {
            return Qt.rgba(fg.r * fg.a + bg.r * (1 - fg.a), fg.g * fg.a + bg.g * (1 - fg.a),
                           fg.b * fg.a + bg.b * (1 - fg.a), 1)
        }
        function sameColor(a, b) {
            a = Qt.color(a); b = Qt.color(b)
            return Math.abs(a.r - b.r) < 0.002 && Math.abs(a.g - b.g) < 0.002
                && Math.abs(a.b - b.b) < 0.002 && Math.abs(a.a - b.a) < 0.002
        }
        // Adding Neon Coast must not move a single classic, light or dusk value: the
        // tokens below are the literals these palettes had before it existed.
        function test_existing_palettes_keep_their_values_data() {
            return [
                {tag: "classic", palette: "classic", card: "#131317", popover: "#1B1B20", t1: "#F3F3F5", accent: "#FF8A3D",
                 bgOuter: "#070709", gradient: false, backdrop: "backdrop.png", logo: "logo.png",
                 card2: "#19191E", card3: "#24242A", dialog: "#141418", bgMid: "#0C0C10", bgInner: "#17171C", warn: "#F5C84B",
                 stroke: Qt.rgba(1, 1, 1, 0.07), t2: Qt.rgba(0.953, 0.953, 0.961, 0.62), t3: Qt.rgba(0.953, 0.953, 0.961, 0.50),
                 accentInk: "#1B0E04", whiteAccent: "#F3F3F5", whiteInk: "#0B0B0E"},
                {tag: "light", palette: "light", card: "#FFFFFF", popover: "#FFFFFF", t1: "#14171F", accent: "#E56717",
                 bgOuter: "#E7EBF2", gradient: false, backdrop: "backdrop-light.png", logo: "logo-light.png",
                 card2: "#F3F5F9", card3: "#E5E9F0", dialog: "#FAFBFD", bgMid: "#F1F3F7", bgInner: "#F9FAFC", warn: "#D97706",
                 stroke: Qt.rgba(0.059, 0.090, 0.165, 0.09), t2: Qt.rgba(0.078, 0.090, 0.122, 0.68), t3: Qt.rgba(0.078, 0.090, 0.122, 0.46),
                 accentInk: "#FFFFFF", whiteAccent: "#1A1E28", whiteInk: "#FFFFFF"},
                {tag: "dusk", palette: "dusk", card: "#161425", popover: "#1D1A2D", t1: "#F7F4FC", accent: "#F287A7",
                 bgOuter: "#100E1D", gradient: true, backdrop: "backdrop-dusk.png", logo: "logo-dusk.png",
                 card2: "#1C192C", card3: "#262238", dialog: "#171526", bgMid: "#161328", bgInner: "#201B34", warn: "#F5C84B",
                 stroke: Qt.rgba(0.88, 0.84, 1, 0.09), t2: Qt.rgba(0.969, 0.957, 0.988, 0.64), t3: Qt.rgba(0.969, 0.957, 0.988, 0.50),
                 accentInk: "#2A0B1E", whiteAccent: "#FFF6FB", whiteInk: "#1E0B1A"}
            ]
        }
        function test_existing_palettes_keep_their_values(data) {
            Theme.paletteName = data.palette
            compare(Theme.neonCoast, false)
            verify(sameColor(Theme.card, data.card), "card")
            verify(sameColor(Theme.popover, data.popover), "popover")
            verify(sameColor(Theme.t1, data.t1), "t1")
            verify(sameColor(Theme.accent, data.accent), "accent")
            verify(sameColor(Theme.bgOuter, data.bgOuter), "bgOuter")
            for (const k of ["card2", "card3", "dialog", "bgMid", "bgInner", "warn", "stroke", "t2", "t3", "accentInk"])
                verify(sameColor(Theme[k], data[k]), k)
            compare(Theme.accentGradient, data.gradient)
            compare(Theme.backdropImage, data.backdrop)
            compare(Theme.logoImage, data.logo)
            // The glass tokens are the card tokens themselves outside Neon Coast.
            verify(sameColor(Theme.glass, Theme.card) && sameColor(Theme.glass2, Theme.card2)
                   && sameColor(Theme.glass3, Theme.card3), "glass == card")
            verify(sameColor(Theme.shadow(0.5), Qt.rgba(0, 0, 0, 0.5)), "shadow stays black")
            verify(sameColor(Theme.accentFrom, "#F0B17B") && sameColor(Theme.accentTo, "#EF6FA3")
                   && sameColor(Theme.accentFar, "#BB96F3"), "dusk gradient stops")
            compare(Theme.d(400), 400)
            compare(Theme.d(800), 800)
            compare(Theme.dLoop(2250), 2250)
            compare(Theme.crisp(600), 600)
            compare(Theme.spring.length, 60)
            compare(Theme.springSoft.length, 48)
            Theme.accentName = "white"
            verify(sameColor(Theme.accent, data.whiteAccent), "white accent")
            verify(sameColor(Theme.accentInk, data.whiteInk), "white accent ink")
        }
        function test_neoncoast_palette_tokens_and_contrast() {
            Theme.paletteName = "neoncoast"
            compare(Theme.neonCoast, true)
            compare(Theme.classic, false)
            compare(Theme.light, false)
            compare(Theme.dusk, false)
            compare(Theme.dark, true)
            compare(Theme.logoImage, "logo.png")
            compare(Theme.backdropImage, "backdrop-neoncoast.png")
            Theme.backdropLevel = 2
            compare(Theme.backdropImage, "backdrop-neoncoast-strong.png")
            verify(sameColor(Theme.accent, "#FF3D9A"), "hot pink accent")
            verify(sameColor(Theme.accentFrom, "#FF7A2F") && sameColor(Theme.accentTo, "#FF2E88")
                   && sameColor(Theme.accentFar, "#3D5AFE"), "orange -> pink -> cobalt")
            compare(Theme.accentGradient, true)
            verify(sameColor(Theme.teal, "#2EE6D6"), "teal secondary")
            // Surfaces that also fill windows, dialogs and video covers stay opaque.
            for (const c of [Theme.card, Theme.card2, Theme.card3, Theme.popover, Theme.dialog, Theme.bgOuter])
                compare(c.a, 1)
            verify(Theme.glass.a < 1 && Theme.glass2.a < 1 && Theme.glass3.a < 1, "glass is translucent")
            // WCAG AA 4.5:1 for t1/t2 on the opaque surfaces and on glass over the backdrop's
            // brightest pixel (the strong backdrop's horizon, measured from the PNG: 133,55,78).
            const horizon = Qt.rgba(133 / 255, 55 / 255, 78 / 255, 1)
            const surfaces = [Theme.card, Theme.card2, Theme.card3, Theme.popover, Theme.dialog,
                              over(Theme.glass, horizon), over(Theme.glass2, horizon), over(Theme.glass3, horizon),
                              over(Theme.glass, Theme.bgOuter)]
            for (let i = 0; i < surfaces.length; ++i) {
                const bg = surfaces[i]
                verify(contrast(Theme.t1, bg) >= 4.5, "t1 on surface " + i)
                verify(contrast(over(Theme.t2, bg), bg) >= 4.5, "t2 on surface " + i)
                verify(contrast(over(Theme.t3, bg), bg) >= 4.5, "t3 on surface " + i)
            }
            verify(contrast(Theme.accentInk, Theme.accent) >= 4.5, "accentInk on accent")
            verify(contrast(Theme.accentInk, Theme.accentFrom) >= 4.5, "accentInk on the gradient start")
            verify(contrast(Theme.accentInk, Theme.accentTo) >= 4.5, "accentInk on the gradient end")
            Theme.accentName = "white"
            verify(contrast(Theme.accentInk, Theme.accent) >= 4.5, "accentInk on the white accent")
            // Crisp motion: transitions at most 200 ms, no overshooting spring.
            compare(Theme.d(400), 200)
            compare(Theme.d(800), 200)
            compare(Theme.d(120), 120)
            compare(Theme.crisp(600), 200)
            compare(Theme.dLoop(2250), 2250)
            compare(Theme.spring, Theme.easeOut)
            compare(Theme.springSoft, Theme.easeOut)
        }
        function test_classic_intro_timing_and_skip() {
            classicRevealSpy.clear()
            classicDoneSpy.clear()
            compare(classicIntro.total, 1520)
            compare(classicIntro.followMusic, false)
            classicIntro.visible = true
            classicIntro.ms = 0
            classicIntro.dismissing = false
            classicIntro.opacity = 1
            classicIntro.start()
            verify(classicIntro.running)
            classicIntro.skip()
            tryCompare(classicRevealSpy, "count", 1, 500)
            tryCompare(classicDoneSpy, "count", 1, 500)
        }
        function test_light_intro_timing_and_skip() {
            lightRevealSpy.clear()
            lightDoneSpy.clear()
            compare(lightIntro.total, 1480)
            compare(lightIntro.followMusic, false)
            lightIntro.visible = true
            lightIntro.ms = 0
            lightIntro.dismissing = false
            lightIntro.opacity = 1
            lightIntro.start()
            verify(lightIntro.running)
            lightIntro.skip()
            tryCompare(lightRevealSpy, "count", 1, 500)
            tryCompare(lightDoneSpy, "count", 1, 500)
        }
    }
}

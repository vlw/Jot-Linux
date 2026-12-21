// Dictation pane — verbatim port of the macOS pane.
import QtQuick
import QtQuick.Layouts

PaneScroll {
    id: pane
    property int r: jot.rev
    readonly property string provider: (r, String(jot.setting("transcriptionProvider") || "gemini"))
    readonly property bool mai: provider === "mai"
    readonly property bool elevenLabs: provider === "elevenlabs"
    readonly property bool gemini: provider === "gemini"
    readonly property bool hydrogen: provider === "hydrogen"
    readonly property bool legacy: (r, jot.setting("legacyTranscribeEndpoint"))
    readonly property bool activeCleanup: (r, elevenLabs ? jot.setting("elevenLabsCleanupPass") : jot.setting("smartCleanupPass"))

    JSection {
        theme: pane.theme
        footer: pane.mai
            ? qsTr("MAI sends audio through OpenRouter to Azure after you release the key. No Live streaming or extra Gemini cleanup. Changes apply to the next dictation or retry.")
            : pane.elevenLabs
            ? qsTr("ElevenLabs Scribe v3 supports Russian and English code-switching with Live streaming and optional Google audio-aware cleanup. Changes apply to the next dictation or retry.")
            : pane.hydrogen
            ? qsTr("After you stop, Jot sends the recording and dictionary terms only to Google. The selected model returns the edited text directly in one request, without a separate transcription pass. Uses your Gemini key.")
            : qsTr("Gemini can stream while you speak with Live enabled. Your Gemini settings are saved separately. Changes apply to the next dictation or retry.")
        JRow {
            theme: pane.theme
            label: qsTr("Transcription service")
            JPicker {
                theme: pane.theme
                options: [
                    { text: "Gemini", value: "gemini" },
                    { text: "Gemini 4", value: "hydrogen" },
                    { text: "ElevenLabs Scribe v3", value: "elevenlabs" },
                    { text: "MAI-Transcribe-2", value: "mai" }
                ]
                current: pane.provider
                onPicked: v => jot.setSetting("transcriptionProvider", v)
            }
        }
        JRow {
            theme: pane.theme
            visible: pane.mai
            label: qsTr("MAI mode")
            JPicker {
                theme: pane.theme
                options: [{ text: "Дословно", value: "verbatim" }, { text: "Со встроенной очисткой", value: "clean" }]
                current: (pane.r, jot.setting("maiStyle"))
                onPicked: v => jot.setSetting("maiStyle", v)
            }
        }
        JRow {
            theme: pane.theme
            visible: pane.hydrogen
            label: qsTr("Model")
            JPicker {
                theme: pane.theme
                options: (pane.r, jot.directGeminiModels()).map(m => ({ text: m, value: m }))
                current: (pane.r, String(jot.setting("directGeminiModel") || "gemini-4-hydrogen"))
                onPicked: v => jot.setSetting("directGeminiModel", v)
            }
            JButton {
                readonly property var st: (pane.r, jot.geminiModelsState())
                theme: pane.theme
                small: true
                icon: "view-refresh"
                text: st.loading ? qsTr("Loading…") : qsTr("Load models")
                enabled: !st.loading && (pane.r, jot.geminiKeyStored())
                onClicked: jot.fetchGeminiModels()
            }
        }
        Text {
            readonly property var st: (pane.r, jot.geminiModelsState())
            Layout.leftMargin: 12
            Layout.rightMargin: 12
            Layout.bottomMargin: 4
            visible: pane.hydrogen && (st.error !== "" || st.message !== "")
            text: st.error !== "" ? st.error : st.message
            font: pane.theme.labelSmall
            color: st.error !== "" ? pane.theme.error : pane.theme.inkVariant
            wrapMode: Text.WordWrap
            Layout.fillWidth: true
        }
        JRow {
            id: effortRow
            readonly property var efforts: (pane.r, jot.directGeminiEfforts())
            theme: pane.theme
            visible: pane.hydrogen && efforts.length > 0
            label: qsTr("Thinking effort")
            JPicker {
                theme: pane.theme
                options: effortRow.efforts.map(e => ({
                    text: e === "minimal" ? qsTr("Minimal")
                        : e === "low" ? qsTr("Low (default)")
                        : e === "medium" ? qsTr("Medium")
                        : e === "high" ? qsTr("High")
                        : e === "xhigh" ? qsTr("Extra high (xhigh)") : e,
                    value: e
                }))
                current: (pane.r, String(jot.setting("directGeminiEffort") || "low"))
                onPicked: v => jot.setSetting("directGeminiEffort", v)
            }
        }
        JRow {
            theme: pane.theme
            visible: pane.hydrogen
            label: qsTr("Soften profanity")
            JSwitch {
                theme: pane.theme
                checked: (pane.r, jot.setting("cleanupSoftenProfanity"))
                onToggled: v => jot.setSetting("cleanupSoftenProfanity", v)
            }
        }
        JRow {
            theme: pane.theme
            visible: pane.hydrogen
            label: qsTr("Clearer technical tasks (strict, no inventing)")
            JSwitch {
                theme: pane.theme
                checked: (pane.r, jot.setting("cleanupTechnicalSpecs"))
                onToggled: v => jot.setSetting("cleanupTechnicalSpecs", v)
            }
        }
        Text {
            Layout.leftMargin: 12
            Layout.rightMargin: 12
            Layout.bottomMargin: 8
            visible: pane.hydrogen && !(pane.r, jot.geminiKeyStored())
            text: qsTr("Add a Gemini API key in Settings → Advanced — Gemini 4 won't run without it.")
            font: pane.theme.labelSmall
            color: pane.theme.error
            wrapMode: Text.WordWrap
            Layout.fillWidth: true
        }
    }

    JSection {
        theme: pane.theme
        footer: qsTr("If no text arrives within this time after you release the key, Jot stops waiting and keeps the recording in History for Retry. Long recordings get 1 extra second per 10 s of audio beyond 30 s. Recordings shorter than the minimum are treated as accidental presses and never sent. The × on the pill cancels waiting at any moment.")
        JRow {
            theme: pane.theme
            label: qsTr("Wait for transcription")
            JPicker {
                theme: pane.theme
                options: [5, 8, 12, 20, 30].map(v => ({ text: qsTr("%1 s").arg(v), value: v }))
                current: (pane.r, Number(jot.setting("transcriptionTimeout")))
                onPicked: v => jot.setSetting("transcriptionTimeout", v)
            }
        }
        JRow {
            theme: pane.theme
            label: qsTr("Minimum recording length")
            JPicker {
                theme: pane.theme
                options: [0.5, 1, 1.5, 2].map(v => ({ text: qsTr("%1 s").arg(v.toLocaleString(Qt.locale(jot.localeName), 'f', v % 1 ? 1 : 0)), value: v }))
                current: (pane.r, Number(jot.setting("minimumRecording")))
                onPicked: v => jot.setSetting("minimumRecording", v)
            }
        }
    }

    JSection {
        theme: pane.theme
        footer: qsTr("Resumes only media paused by Jot. Works with every player that supports MPRIS — browsers, Spotify, VLC, mpv and more.")
        JRow {
            theme: pane.theme
            label: qsTr("Pause music and videos while recording")
            JSwitch { theme: pane.theme; checked: (pane.r, jot.setting("pauseMediaWhileRecording")); onToggled: v => jot.setSetting("pauseMediaWhileRecording", v) }
        }
    }

    JSection {
        theme: pane.theme
        footer: qsTr("The resting dot grows into a Dictate button on hover; click it for hands-free. Off = the pill appears only while dictating.")
        JRow {
            theme: pane.theme
            label: qsTr("Sounds")
            JSwitch { theme: pane.theme; checked: (pane.r, jot.setting("soundsEnabled")); onToggled: v => jot.setSetting("soundsEnabled", v) }
        }
        JRow {
            theme: pane.theme
            visible: (pane.r, jot.setting("soundsEnabled"))
            label: qsTr("Sound volume")
            JSlider {
                id: soundVol
                theme: pane.theme
                from: 0; to: 100; stepSize: 1
                value: (pane.r, Number(jot.setting("soundVolume")))
                onMoved: {
                    jot.setSetting("soundVolume", Math.round(value))
                    soundPreview.restart()
                }
            }
            Text {
                text: Math.round(soundVol.value) + "%"
                font: pane.theme.body
                color: pane.theme.inkVariant
                Layout.preferredWidth: 48
                horizontalAlignment: Text.AlignRight
            }
            Timer { id: soundPreview; interval: 180; onTriggered: jot.previewSound() }
        }
        JRow {
            theme: pane.theme
            label: qsTr("Show resting indicator")
            JSwitch { theme: pane.theme; checked: (pane.r, jot.setting("showIdleIndicator")); onToggled: v => jot.setSetting("showIdleIndicator", v) }
        }
    }

    JSection {
        theme: pane.theme
        visible: pane.gemini
        footer: pane.activeCleanup
            ? qsTr("Automatically switched to verbatim while text cleanup is on so Gemini's built-in smart mode cannot drop phrases before cleanup.")
            : qsTr("Removes filler words and applies self-corrections (\"at 2 — actually 3\") as it transcribes. Can occasionally drop contrasts or negations — turn off for word-for-word dictation, or enable text cleanup below for full audio-aware editing.")
        JRow {
            theme: pane.theme
            enabled: !pane.activeCleanup
            label: qsTr("Smart transcription")
            JSwitch {
                theme: pane.theme
                enabled: !pane.activeCleanup
                checked: (pane.r, jot.setting("smartTranscription"))
                onToggled: v => jot.setSetting("smartTranscription", v)
            }
        }
    }

    JSection {
        theme: pane.theme
        visible: pane.gemini || pane.elevenLabs
        footer: qsTr("Shortens filler and repeated ideas while keeping your meaning, uncertainty, names and numbers. The model listens to the recording again and fixes misheard words and endings. Uses one extra Gemini request; if an edit fails validation or times out, the original transcript is kept. Every finished transcript stays on the clipboard, even if automatic insertion fails.")
        JRow {
            theme: pane.theme
            label: pane.elevenLabs ? qsTr("Google text cleanup") : qsTr("Remove repetition and tidy up text")
            JSwitch {
                theme: pane.theme
                checked: pane.activeCleanup
                onToggled: v => jot.setSetting(pane.elevenLabs ? "elevenLabsCleanupPass" : "smartCleanupPass", v)
            }
        }
        JRow {
            theme: pane.theme
            visible: pane.activeCleanup
            label: qsTr("Cleanup model")
            JPicker {
                theme: pane.theme
                property string cur: (pane.r, String(jot.setting("cleanupModelOverride") || ""))
                options: {
                    var presets = [
                        { text: qsTr("gemini-3.6-flash — fast (~2 s)"), value: "gemini-3.6-flash" },
                        { text: qsTr("gemini-3.8-flash — default (~3 s)"), value: "" },
                        { text: qsTr("gemini-4-hydrogen — Gemini 4, audio + reasoning"), value: "gemini-4-hydrogen" },
                        { text: qsTr("gemini-3.5-flash-lite — faster and cheaper"), value: "gemini-3.5-flash-lite" }
                    ]
                    var known = ["", "gemini-3.6-flash", "gemini-3.8-flash", "gemini-4-hydrogen", "gemini-3.5-flash-lite"]
                    if (cur !== "" && known.indexOf(cur) < 0)
                        presets.push({ text: qsTr("%1 — set in Advanced").arg(cur), value: cur })
                    return presets
                }
                current: cur === "gemini-3.8-flash" ? "" : cur
                onPicked: v => jot.setSetting("cleanupModelOverride", v)
            }
        }
        JRow {
            theme: pane.theme
            visible: pane.activeCleanup
            label: qsTr("Soften profanity")
            JSwitch {
                theme: pane.theme
                checked: (pane.r, jot.setting("cleanupSoftenProfanity"))
                onToggled: v => jot.setSetting("cleanupSoftenProfanity", v)
            }
        }
        JRow {
            theme: pane.theme
            visible: pane.activeCleanup
            label: qsTr("Clearer technical tasks (strict, no inventing)")
            JSwitch {
                theme: pane.theme
                checked: (pane.r, jot.setting("cleanupTechnicalSpecs"))
                onToggled: v => jot.setSetting("cleanupTechnicalSpecs", v)
            }
        }
        Text {
            Layout.leftMargin: 12
            Layout.bottomMargin: 8
            visible: pane.elevenLabs && pane.activeCleanup && !(pane.r, jot.geminiKeyStored())
            text: qsTr("Add a Gemini API key in Settings → Advanced — cleanup won't run without it.")
            font: pane.theme.labelSmall
            color: pane.theme.error
            wrapMode: Text.WordWrap
            Layout.fillWidth: true
        }
    }

    JSection {
        theme: pane.theme
        header: qsTr("Experimental")
        footer: {
            pane.r
            if (pane.mai || pane.hydrogen)
                return qsTr("Live is available with Gemini and ElevenLabs. Your Live setting is preserved when you use %1.")
                    .arg(pane.hydrogen ? "Gemini 4" : "MAI")
            if (pane.gemini && pane.legacy) return qsTr("Live transcription is unavailable while the legacy transcription endpoint is on in Advanced.")
            var base = qsTr("Loud rooms judges your voice against the actual room noise instead of a fixed level. Live streams your voice as you speak instead of uploading at the end, then applies the same text cleanup. If the connection stumbles it falls back to the saved recording.")
            var summary = jot.liveSummary()
            return summary ? base + "\n" + summary : base
        }
        JRow {
            theme: pane.theme
            label: qsTr("Better hearing in loud rooms")
            JSwitch { theme: pane.theme; checked: (pane.r, jot.setting("experimentalNoiseHandling")); onToggled: v => jot.setSetting("experimentalNoiseHandling", v) }
        }
        JRow {
            theme: pane.theme
            visible: !pane.hydrogen
            label: qsTr("Live transcription")
            enabled: pane.elevenLabs || (pane.gemini && !pane.legacy)
            JSwitch {
                theme: pane.theme
                enabled: pane.elevenLabs || (pane.gemini && !pane.legacy)
                checked: (pane.r, pane.elevenLabs ? jot.setting("elevenLabsLive") : jot.setting("liveTranscription"))
                onToggled: v => jot.setSetting(pane.elevenLabs ? "elevenLabsLive" : "liveTranscription", v)
            }
        }
    }
    Item { Layout.preferredHeight: 12 }
}

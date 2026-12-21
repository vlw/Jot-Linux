// Advanced pane — API keys (Secret Service), model overrides, legacy endpoint.
import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts

PaneScroll {
    id: pane
    property int r: jot.rev
    property string geminiStatus: (r, jot.geminiKeyStored()) ? "stored" : "missing"
    property string orMessage: ""
    property bool orChecking: false
    property string elMessage: ""
    property bool elChecking: false

    Component.onCompleted: if (visible) jot.refreshBalances(false)
    onVisibleChanged: {
        if (!visible) return
        jot.refreshBalances(false)
        endpoint.text = jot.setting("endpointOverride") || ""
        transcribeModel.text = jot.setting("transcribeModelOverride") || ""
        cleanupModel.text = jot.setting("cleanupModelOverride") || ""
    }

    Connections {
        target: jot
        function onGeminiKeyResult(status, message) {
            if (status === "rejected") { pane.geminiStatus = "invalid"; return }
            geminiField.text = ""
            pane.geminiStatus = status === "savedOffline" ? "savedOffline"
                              : status === "saveFailed" ? "saveFailed" : "valid"
        }
        function onOpenRouterResult(ok, message) {
            pane.orChecking = false
            pane.orMessage = ok ? "" : message
            if (ok) orField.text = ""
        }
        function onElevenLabsResult(ok, message) {
            pane.elChecking = false
            pane.elMessage = ok ? "" : message
            if (ok) elField.text = ""
        }
    }

    JSection {
        theme: pane.theme
        header: qsTr("Gemini API key")
        footer: qsTr("Stored in your desktop's secret store (KWallet) and only ever sent to Google.")
        JRow {
            theme: pane.theme
            label: qsTr("API key")
            JField {
                id: geminiField
                theme: pane.theme
                secret: true
                code: true
                implicitWidth: 300
                placeholder: (pane.r, jot.geminiKeyStored())
                    ? qsTr("%1  (KWallet)").arg(jot.geminiKeyMask())
                    : qsTr("Paste your key")
                onAccepted: saveGemini.clicked()
            }
            JIcon {
                size: 16
                name: pane.geminiStatus === "valid" || pane.geminiStatus === "stored" || pane.geminiStatus === "savedOffline" ? "dialog-ok-apply"
                    : pane.geminiStatus === "invalid" || pane.geminiStatus === "saveFailed" ? "window-close"
                    : pane.geminiStatus === "validating" ? "view-refresh" : "dialog-password"
                color: pane.geminiStatus === "valid" ? pane.theme.success
                     : (pane.geminiStatus === "invalid" || pane.geminiStatus === "saveFailed") ? pane.theme.error : pane.theme.inkVariant
            }
        }
        Text {
            Layout.fillWidth: true
            Layout.leftMargin: 12
            Layout.rightMargin: 12
            visible: text !== ""
            wrapMode: Text.WordWrap
            font: pane.theme.labelSmall
            color: pane.geminiStatus === "savedOffline" ? pane.theme.inkVariant : pane.theme.error
            text: pane.geminiStatus === "invalid" && jot.geminiKeyStored() ? qsTr("That key didn't work — your saved key is unchanged.")
                : pane.geminiStatus === "invalid" ? qsTr("That key didn't work — check it in AI Studio.")
                : pane.geminiStatus === "saveFailed" ? qsTr("The key validated but couldn't be saved to your wallet — try again.")
                : pane.geminiStatus === "savedOffline" ? qsTr("You look offline — key saved; it'll be checked on your first dictation.") : ""
        }
        Item {
            Layout.fillWidth: true
            Layout.margins: 12
            implicitHeight: geminiActions.implicitHeight
            Flow {
                id: geminiActions
                width: parent.width
                spacing: 8
                JButton {
                    id: saveGemini
                    theme: pane.theme
                    text: geminiField.text.trim() === "" && (pane.r, jot.geminiKeyStored()) ? qsTr("Validate Saved Key") : qsTr("Save & Validate")
                    enabled: pane.geminiStatus !== "validating" && (geminiField.text.trim() !== "" || (pane.r, jot.geminiKeyStored()))
                    onClicked: { pane.geminiStatus = "validating"; jot.validateGeminiKey(geminiField.text, false) }
                }
                JButton {
                    theme: pane.theme
                    text: qsTr("Copy")
                    doneText: qsTr("Copied")
                    visible: (pane.r, jot.geminiKeyStored())
                    onClicked: jot.copyStoredKey("gemini")
                }
                JButton {
                    theme: pane.theme
                    kind: "destructive"
                    text: qsTr("Remove Key…")
                    visible: (pane.r, jot.geminiKeyStored())
                    onClicked: { jot.removeGeminiKey(); pane.geminiStatus = "missing" }
                }
                JButton { theme: pane.theme; kind: "link"; height: 30; text: qsTr("Get a key in Google AI Studio"); onClicked: jot.openUrl("https://aistudio.google.com/apikey") }
            }
        }
        BalanceBar {
            theme: pane.theme
            provider: "gemini"
            stored: (pane.r, jot.geminiKeyStored())
            billingLabel: qsTr("Cloud Billing")
            billingUrl: "https://console.cloud.google.com/billing"
        }
    }

    JSection {
        theme: pane.theme
        header: qsTr("ElevenLabs API key — Scribe v3")
        footer: qsTr("Stored separately in your desktop's secret store (KWallet) and sent only to ElevenLabs. Scoped speech-to-text keys are supported.")
        JRow {
            theme: pane.theme
            label: qsTr("ElevenLabs API key")
            JField {
                id: elField
                theme: pane.theme
                secret: true
                code: true
                implicitWidth: 300
                placeholder: (pane.r, jot.elevenLabsKeyStored())
                    ? qsTr("%1  (KWallet)").arg(jot.elevenLabsKeyMask())
                    : qsTr("Paste your ElevenLabs key")
            }
        }
        Item {
            Layout.fillWidth: true
            Layout.margins: 12
            implicitHeight: elActions.implicitHeight
            Flow {
                id: elActions
                width: parent.width
                spacing: 8
                JButton {
                    theme: pane.theme
                    text: elField.text === "" ? qsTr("Validate Saved Key") : qsTr("Save & Validate")
                    enabled: !pane.elChecking && (elField.text !== "" || (pane.r, jot.elevenLabsKeyStored()))
                    onClicked: { pane.elChecking = true; pane.elMessage = qsTr("Checking ElevenLabs…"); jot.validateElevenLabsKey(elField.text) }
                }
                JButton {
                    theme: pane.theme
                    text: qsTr("Copy")
                    doneText: qsTr("Copied")
                    visible: (pane.r, jot.elevenLabsKeyStored())
                    enabled: !pane.elChecking
                    onClicked: jot.copyStoredKey("elevenlabs")
                }
                JButton {
                    theme: pane.theme
                    kind: "destructive"
                    text: qsTr("Remove ElevenLabs Key")
                    visible: (pane.r, jot.elevenLabsKeyStored())
                    enabled: !pane.elChecking
                    onClicked: pane.elMessage = jot.removeElevenLabsKey() ? qsTr("ElevenLabs key removed") : qsTr("Could not remove the ElevenLabs key from the wallet")
                }
                Item {
                    visible: pane.elChecking
                    width: 20; height: 30
                    BusyIndicator { anchors.centerIn: parent; running: pane.elChecking; width: 20; height: 20 }
                }
                JButton { theme: pane.theme; kind: "link"; height: 30; text: qsTr("ElevenLabs API keys"); onClicked: jot.openUrl("https://elevenlabs.io/app/settings/api-keys") }
            }
        }
        BalanceBar {
            theme: pane.theme
            provider: "elevenlabs"
            stored: (pane.r, jot.elevenLabsKeyStored())
        }
        Text {
            Layout.leftMargin: 12
            Layout.rightMargin: 12
            Layout.bottomMargin: 8
            visible: pane.elMessage !== ""
            text: pane.elMessage
            font: pane.theme.labelSmall
            color: pane.theme.error
            wrapMode: Text.WordWrap
            Layout.fillWidth: true
        }
    }

    JSection {
        theme: pane.theme
        header: qsTr("OpenRouter API key — MAI")
        footer: qsTr("Stored separately in Jot's wallet entry. Sent only to OpenRouter. Audio is processed by Azure.")
        JRow {
            theme: pane.theme
            label: qsTr("OpenRouter API key")
            JField {
                id: orField
                theme: pane.theme
                secret: true
                code: true
                implicitWidth: 300
                placeholder: (pane.r, jot.openRouterKeyStored())
                    ? qsTr("%1  (KWallet)").arg(jot.openRouterKeyMask())
                    : qsTr("Paste your OpenRouter key")
            }
        }
        Item {
            Layout.fillWidth: true
            Layout.margins: 12
            implicitHeight: orActions.implicitHeight
            Flow {
                id: orActions
                width: parent.width
                spacing: 8
                JButton {
                    theme: pane.theme
                    text: orField.text === "" ? qsTr("Validate Saved Key") : qsTr("Save & Validate")
                    enabled: !pane.orChecking && (orField.text !== "" || (pane.r, jot.openRouterKeyStored()))
                    onClicked: { pane.orChecking = true; pane.orMessage = qsTr("Checking OpenRouter…"); jot.validateOpenRouterKey(orField.text) }
                }
                JButton {
                    theme: pane.theme
                    text: qsTr("Copy")
                    doneText: qsTr("Copied")
                    visible: (pane.r, jot.openRouterKeyStored())
                    enabled: !pane.orChecking
                    onClicked: jot.copyStoredKey("openrouter")
                }
                JButton {
                    theme: pane.theme
                    kind: "destructive"
                    text: qsTr("Remove OpenRouter Key")
                    visible: (pane.r, jot.openRouterKeyStored())
                    enabled: !pane.orChecking
                    onClicked: pane.orMessage = jot.removeOpenRouterKey() ? qsTr("OpenRouter key removed") : qsTr("Could not remove the OpenRouter key from the wallet")
                }
                Item {
                    visible: pane.orChecking
                    width: 20; height: 30
                    BusyIndicator { anchors.centerIn: parent; running: pane.orChecking; width: 20; height: 20 }
                }
                JButton { theme: pane.theme; kind: "link"; height: 30; text: qsTr("OpenRouter keys and credits"); onClicked: jot.openUrl("https://openrouter.ai/settings/keys") }
            }
        }
        BalanceBar {
            theme: pane.theme
            provider: "openrouter"
            stored: (pane.r, jot.openRouterKeyStored())
        }
        Text {
            Layout.leftMargin: 12
            Layout.rightMargin: 12
            Layout.bottomMargin: 8
            visible: pane.orMessage !== ""
            text: pane.orMessage
            font: pane.theme.labelSmall
            color: pane.theme.error
            wrapMode: Text.WordWrap
            Layout.fillWidth: true
        }
    }

    JSection {
        theme: pane.theme
        header: qsTr("Gemini model overrides")
        footer: qsTr("Preview models get renamed — override here if a model 404s. Leave blank for defaults — every edit saves as you type.")
        JRow {
            theme: pane.theme
            label: qsTr("Endpoint")
            JField {
                id: endpoint
                theme: pane.theme; code: true; implicitWidth: 340
                placeholder: "https://generativelanguage.googleapis.com"
                text: jot.setting("endpointOverride") || ""
                onEdited: jot.setSetting("endpointOverride", text)
            }
        }
        Text {
            Layout.fillWidth: true
            Layout.leftMargin: 12
            Layout.rightMargin: 12
            visible: endpoint.text.trim() !== "" && !jot.usableEndpoint(endpoint.text)
            wrapMode: Text.WordWrap
            text: qsTr("Not a valid http(s) URL — the default endpoint is being used.")
            font: pane.theme.labelSmall
            color: pane.theme.error
        }
        JRow {
            theme: pane.theme
            label: qsTr("Transcription model")
            JField {
                id: transcribeModel
                theme: pane.theme; code: true; implicitWidth: 340
                placeholder: "gemini-3.5-transcribe"
                text: jot.setting("transcribeModelOverride") || ""
                onEdited: jot.setSetting("transcribeModelOverride", text)
            }
        }
        JRow {
            theme: pane.theme
            label: qsTr("Formatting model")
            JField {
                id: cleanupModel
                theme: pane.theme; code: true; implicitWidth: 340
                placeholder: "gemini-3.8-flash"
                text: jot.setting("cleanupModelOverride") || ""
                onEdited: jot.setSetting("cleanupModelOverride", text)
            }
        }
    }

    JSection {
        theme: pane.theme
        footer: qsTr("For Gemini, Jot uses the newer interactions endpoint, which is what makes Smart transcription possible. If it starts misbehaving, this switches back to the older one — transcription still works, but it will be word-for-word and Smart transcription will have no effect.")
        JRow {
            theme: pane.theme
            label: qsTr("Use the previous transcription endpoint")
            JSwitch { theme: pane.theme; checked: (pane.r, jot.setting("legacyTranscribeEndpoint")); onToggled: v => jot.setSetting("legacyTranscribeEndpoint", v) }
        }
    }
    Item { Layout.preferredHeight: 12 }

    component BalanceBar: ColumnLayout {
        id: bar
        property var theme
        property string provider: ""
        property bool stored: false
        property string billingLabel: ""
        property string billingUrl: ""
        readonly property var info: (pane.r, jot.providerBalance(provider))
        visible: stored
        Layout.fillWidth: true
        Layout.leftMargin: 12
        Layout.rightMargin: 12
        Layout.bottomMargin: 10
        spacing: 6

        RowLayout {
            Layout.fillWidth: true
            spacing: 8
            Text {
                Layout.fillWidth: true
                Layout.minimumWidth: 0
                wrapMode: Text.WordWrap
                font: bar.theme.labelSmall
                color: bar.info.error !== "" ? bar.theme.error : bar.theme.inkVariant
                text: bar.info.checking ? qsTr("Checking balance…")
                    : bar.info.error !== "" ? bar.info.error
                    : bar.info.summary !== "" ? bar.info.summary
                    : qsTr("Not checked yet")
            }
            JButton {
                visible: bar.billingLabel !== "" && bar.billingUrl !== "" && !bar.info.hasBalance && bar.info.error === ""
                theme: bar.theme
                kind: "link"
                text: bar.billingLabel
                onClicked: jot.openUrl(bar.billingUrl)
            }
            Text {
                visible: bar.info.checkedTime !== "" && !bar.info.checking
                text: bar.info.checkedTime
                font: bar.theme.labelSmall
                color: Qt.rgba(bar.theme.inkVariant.r, bar.theme.inkVariant.g, bar.theme.inkVariant.b, 0.7)
            }
            JButton {
                theme: bar.theme
                small: true
                icon: "view-refresh"
                text: qsTr("Refresh")
                enabled: !bar.info.checking
                onClicked: jot.refreshProviderBalance(bar.provider, true)
            }
        }

        Rectangle {
            visible: bar.info.hasBalance
            Layout.fillWidth: true
            implicitHeight: 6
            radius: 3
            color: Qt.rgba(bar.theme.inkVariant.r, bar.theme.inkVariant.g, bar.theme.inkVariant.b, 0.16)
            Rectangle {
                width: parent.width * Math.max(0, Math.min(1, Number(bar.info.percent) / 100.0))
                height: parent.height
                radius: 3
                color: bar.info.percent <= 10 ? bar.theme.error
                     : bar.info.percent <= 25 ? bar.theme.tileOrange
                     : bar.theme.gGreen
                Behavior on width { NumberAnimation { duration: 220; easing.type: Easing.OutCubic } }
            }
        }
    }
}

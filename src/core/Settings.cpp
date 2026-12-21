// Port of Jot (Apache-2.0, Copyright 2026 Google LLC) to Linux/Qt.
#include "Settings.h"
#include "SecretStore.h"
#include "../net/GeminiClient.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSet>
#include <QUrl>

namespace jot {

Settings &Settings::instance()
{
    static Settings s;
    return s;
}

Settings::Settings(QObject *parent)
    : QObject(parent)
    , m_settings(QSettings::IniFormat, QSettings::UserScope, "jot-linux", "Jot")
{
}

QVariant Settings::value(const QString &key, const QVariant &def) const
{
    return m_settings.value(key, def);
}

void Settings::set(const QString &key, const QVariant &v)
{
    if (!v.isValid() || (v.typeId() == QMetaType::QString && v.toString().isNull()))
        m_settings.remove(key);
    else
        m_settings.setValue(key, v);
    m_settings.sync();
    emit changed(key);
}

void Settings::remove(const QString &key)
{
    m_settings.remove(key);
    m_settings.sync();
    emit changed(key);
}

TranscriptionProvider Settings::transcriptionProvider() const
{
    const QString raw = value("transcriptionProvider", "gemini").toString();
    if (raw == "hydrogen") return TranscriptionProvider::Hydrogen;
    if (raw == "mai") return TranscriptionProvider::MAI;
    if (raw == "elevenlabs") return TranscriptionProvider::ElevenLabs;
    return TranscriptionProvider::Gemini;
}

QString Settings::normalizeThinkingEffort(const QString &effort)
{
    const QString e = effort.trimmed().toLower();
    if (e == "minimal" || e == "low" || e == "medium" || e == "high" || e == "xhigh") return e;
    return QStringLiteral("low");
}

QString Settings::directGeminiModel() const
{
    const QString m = value("directGeminiModel").toString().trimmed();
    return m.isEmpty() ? QStringLiteral("gemini-4-hydrogen") : m;
}

void Settings::setDirectGeminiModel(const QString &model)
{
    const QString m = model.trimmed();
    const QString resolved = m.isEmpty() ? QStringLiteral("gemini-4-hydrogen") : m;
    set("directGeminiModel", resolved);
    const bool thinking = directGeminiThinking();
    const QString coerced = GeminiClient::resolveThinkingEffort(resolved, directGeminiEffort(), thinking);
    if (coerced != "off" && coerced != directGeminiEffort())
        set("directGeminiEffort", coerced);
}

QString Settings::directGeminiEffort() const
{
    return normalizeThinkingEffort(value("directGeminiEffort", QStringLiteral("low")).toString());
}

void Settings::setDirectGeminiEffort(const QString &effort)
{
    const QString resolved = GeminiClient::resolveThinkingEffort(
        directGeminiModel(), normalizeThinkingEffort(effort), directGeminiThinking());
    if (resolved != "off") set("directGeminiEffort", resolved);
}

bool Settings::directGeminiThinking() const
{
    const QString model = directGeminiModel();
    for (const auto &info : cachedGeminiModels()) {
        if (info.id == model) return info.thinking;
    }
    return GeminiClient::defaultSupportsThinking(model);
}

QList<GeminiModelInfo> Settings::cachedGeminiModels() const
{
    QList<GeminiModelInfo> out;
    auto appendUnique = [&](const QString &id, bool thinking) {
        const QString t = id.trimmed();
        if (t.isEmpty()) return;
        for (const auto &e : out) if (e.id == t) return;
        out << GeminiModelInfo{t, thinking};
    };
    const QVariant raw = value("cachedGeminiModels");
    if (raw.typeId() == QMetaType::QString) {
        const QJsonDocument doc = QJsonDocument::fromJson(raw.toString().toUtf8());
        if (doc.isArray()) {
            for (const auto &v : doc.array()) {
                const QJsonObject o = v.toObject();
                const QString id = o.value("id").toString();
                const bool th = o.contains("thinking")
                    ? o.value("thinking").toBool()
                    : GeminiClient::defaultSupportsThinking(id);
                appendUnique(id, th);
            }
            return out;
        }
    }
    // Backward compatibility with plain string-list caches.
    for (const QString &m : raw.toStringList())
        appendUnique(m, GeminiClient::defaultSupportsThinking(m));
    return out;
}

void Settings::setCachedGeminiModels(const QList<GeminiModelInfo> &models)
{
    if (models.isEmpty()) {
        remove("cachedGeminiModels");
        return;
    }
    QJsonArray arr;
    QSet<QString> seen;
    for (const auto &m : models) {
        const QString t = m.id.trimmed();
        if (t.isEmpty() || seen.contains(t)) continue;
        seen.insert(t);
        arr << QJsonObject{{"id", t}, {"thinking", m.thinking}};
    }
    set("cachedGeminiModels", QString::fromUtf8(QJsonDocument(arr).toJson(QJsonDocument::Compact)));
}

TranscriptionOptions Settings::normalizedOptions(TranscriptionOptions o)
{
    // Direct Gemini one-shot dictation always uses Google's standard endpoint and its own
    // model + validated thinking effort, never inheriting custom endpoints or a second pass.
    if (o.provider == TranscriptionProvider::Hydrogen) {
        o.geminiConfig = GeminiConfig{};
        const QString m = o.directGeminiModel.trimmed();
        o.geminiConfig.transcribeModel = m.isEmpty() ? QStringLiteral("gemini-4-hydrogen") : m;
        o.geminiConfig.thinkingLevel = GeminiClient::resolveThinkingEffort(
            o.geminiConfig.transcribeModel, o.directGeminiEffort, o.directGeminiThinking);
        o.formatting.nativeSmart = false;
        o.formatting.cleanupPass = false;
        o.live = false;
    }
    return o;
}

TranscriptionOptions Settings::transcriptionOptions() const
{
    TranscriptionOptions o;
    o.provider = transcriptionProvider();
    o.maiStyle = maiStyle();
    o.geminiConfig = geminiConfig();
    o.formatting = formattingPolicy();
    o.directGeminiModel = directGeminiModel();
    o.directGeminiEffort = directGeminiEffort();
    o.directGeminiThinking = directGeminiThinking();
    o.elevenLabsCleanupPass = elevenLabsCleanupPass();
    o.elevenLabsLive = elevenLabsLive();
    o.legacy = usesLegacyTranscribeEndpoint();
    o.live = liveTranscriptionActive();
    return normalizedOptions(std::move(o));
}

bool Settings::hasSelectedAPIKey() const
{
    switch (transcriptionProvider()) {
    case TranscriptionProvider::Gemini:
    case TranscriptionProvider::Hydrogen: return !SecretStore::instance().geminiKey().isEmpty();
    case TranscriptionProvider::MAI: return !SecretStore::instance().openRouterKey().isEmpty();
    case TranscriptionProvider::ElevenLabs: return !SecretStore::instance().elevenLabsKey().isEmpty();
    }
    return false;
}

QString Settings::usableEndpointURL(const QString &raw)
{
    const QString t = raw.trimmed();
    if (t.isEmpty()) return {};
    QUrl url(t);
    const QString scheme = url.scheme().toLower();
    if (!url.isValid() || (scheme != "http" && scheme != "https")) return {};
    return t;
}

GeminiConfig Settings::geminiConfig() const
{
    GeminiConfig c;
    const QString ep = usableEndpointURL(endpointOverride());
    if (!ep.isEmpty()) c.endpoint = ep;
    if (!transcribeModelOverride().trimmed().isEmpty()) c.transcribeModel = transcribeModelOverride().trimmed();
    if (!cleanupModelOverride().trimmed().isEmpty()) c.cleanupModel = cleanupModelOverride().trimmed();
    while (c.endpoint.endsWith('/')) c.endpoint.chop(1);
    return c;
}

QList<MicEntry> Settings::microphonePriority() const
{
    QList<MicEntry> out;
    const QByteArray raw = value("microphonePriority").toByteArray();
    if (!raw.isEmpty()) {
        for (const auto &v : QJsonDocument::fromJson(raw).array()) {
            const QJsonObject o = v.toObject();
            MicEntry e;
            e.id = o.value("id").toString();
            e.name = o.value("name").toString();
            e.isUSB = o.value("isUSB").toBool();
            e.isBluetooth = o.value("isBluetooth").toBool();
            if (!e.id.isEmpty()) out << e;
        }
    }
    return out;
}

void Settings::setMicrophonePriority(const QList<MicEntry> &list)
{
    QJsonArray arr;
    for (const auto &e : list) {
        arr << QJsonObject{
            {"id", e.id},
            {"name", e.name},
            {"isUSB", e.isUSB},
            {"isBluetooth", e.isBluetooth},
        };
    }
    set("microphonePriority", QJsonDocument(arr).toJson(QJsonDocument::Compact));
}

QList<MicEntry> Settings::mergeMicrophonePriority(const QList<MicEntry> &stored, const QList<MicEntry> &connected)
{
    QList<MicEntry> list = stored;
    QSet<QString> connectedIDs;
    for (const auto &c : connected) connectedIDs.insert(c.id);

    // Re-resolve USB mics whose PipeWire source name changed after switching USB ports.
    for (auto &entry : list) {
        if (!entry.isUSB || connectedIDs.contains(entry.id)) continue;
        QSet<QString> known;
        for (const auto &k : list) known.insert(k.id);
        QList<MicEntry> matches;
        for (const auto &c : connected) {
            if (c.isUSB && c.name == entry.name && !known.contains(c.id)) matches << c;
        }
        if (matches.size() == 1) entry.id = matches.first().id;
    }

    // Refresh names for connected entries.
    for (auto &entry : list) {
        for (const auto &c : connected) {
            if (c.id == entry.id) {
                entry.name = c.name;
                entry.isUSB = c.isUSB;
                entry.isBluetooth = c.isBluetooth;
                break;
            }
        }
    }

    // Add newly seen devices: Bluetooth headsets outrank wired mics by default.
    for (const auto &mic : connected) {
        bool exists = false;
        for (const auto &e : list) if (e.id == mic.id) { exists = true; break; }
        if (exists) continue;
        if (mic.isBluetooth) {
            qsizetype insertAt = list.size();
            for (qsizetype i = 0; i < list.size(); ++i) {
                if (!list[i].isBluetooth) { insertAt = i; break; }
            }
            list.insert(insertAt, mic);
        } else {
            list << mic;
        }
    }
    return list;
}

} // namespace jot

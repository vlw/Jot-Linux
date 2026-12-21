// Port of Jot (Apache-2.0, Copyright 2026 Google LLC) — EarconPlayer.
#pragma once

#include <QAudioFormat>
#include <QByteArray>
#include <QHash>
#include <QObject>
#include <QPointer>

class QAudioSink;
class QBuffer;
class QMediaDevices;

namespace jot {

class Earcons : public QObject {
    Q_OBJECT
public:
    enum class Sound { Start, Stop, Lock, Success, Cancel, Error, Celebration };
    static Earcons &instance();
    void preload();
    void play(Sound s);

private:
    struct Clip {
        QByteArray pcm;
        QAudioFormat format;
    };
    Earcons() = default;
    void stopCurrent();
    QHash<int, Clip> m_clips;
    QPointer<QAudioSink> m_sink;
    QPointer<QBuffer> m_buffer;
    QMediaDevices *m_devices = nullptr;
    QByteArray m_outputId;
};

} // namespace jot

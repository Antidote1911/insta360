#pragma once

#include <QObject>
#include <QString>

class QThread;

// The sound of the monitor. The picture leads: the player says "the clip is at `seconds` now"
// each time it (re)starts its clock, and the sound plays on from there at its own pace, in its
// own thread, until stop(). Muted: nothing is opened nor played.
class AudioPreview : public QObject {
    Q_OBJECT
public:
    explicit AudioPreview(QObject *parent = nullptr);
    ~AudioPreview() override;

    void play(const QString &file, double seconds); // seconds: clip time, as Previewer gives it
    void stop();
    void setMuted(bool muted);
    bool muted() const { return m_muted; }

signals:
    void failed(const QString &message);

private:
    class Worker;
    QThread *m_thread;
    Worker *m_worker;
    bool m_muted = false;
};

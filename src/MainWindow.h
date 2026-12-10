#pragma once

#include "Exporter.h"

#include <QHash>
#include <QList>
#include <QMainWindow>
#include <QPointer>

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <thread>

class QDialog;
class Language;
class QListWidget;
class QComboBox;
class QSpinBox;
class QDoubleSpinBox;
class QCheckBox;
class QLineEdit;
class QLabel;
class AudioPreview;
class MonitorView;
class RangeSlider;
class TimelineWidget;
class QProgressBar;
class QPlainTextEdit;
class QPushButton;
class QOffscreenSurface;
class QSplitter;
class QThread;
class QTimer;

class MainWindow : public QMainWindow {
    Q_OBJECT
public:
    explicit MainWindow(Language &language, QWidget *parent = nullptr);
    ~MainWindow() override;
    // debug (INSV360_GUI_TEST=file.insv, INSV360_GUI_TEST_DIR=output folder): marks two parts of the
    // file, starts the export as the "Exporter" button does, prints the log and exits
    void selfTest(const QString &file, const QString &outDir);

protected:
    void dragEnterEvent(QDragEnterEvent *e) override;
    void dropEvent(QDropEvent *e) override;
    void closeEvent(QCloseEvent *e) override;

private:
    void addFiles(const QStringList &files);
    ExportSettings settingsFor(const QString &input) const;
    void updatePreview();            // exact frame at the slider position
    void requestPreview(bool fast);  // fast: nearest key frame before the position (while dragging)
    void openExportSettings();
    void startExport();
    void startJobs();      // starts queued exports while fewer than m_parallelNow are running
    void finishExport();   // all exports done: joins the clips if asked
    void updateProgress();
    void setBusy(bool busy);
    void appendLog(const QString &s);
    void restoreDefaults();
    void fileChanged();
    void refreshMarks();
    double currentTime() const; // position of the time slider, seconds
    void markIn();
    void markOut();
    void addToTimeline();
    void refreshTimeline(int select = -2); // select: clip to select, -2 = keep the selection
    void openClip(int index);   // shows a clip of the timeline in the monitor, with its marks

    // Monitor: one selection at a time (in / out marks on the current file); "Ajouter à la
    // timeline" turns it into a clip. The timeline is what gets exported.
    struct Clip { QString file; double in = 0, out = 0; };
    struct Job { ExportSettings settings; int number = 0; };
    QList<Clip> m_timeline;
    QList<Job> m_queue;
    double m_duration = 0; // of the current file, seconds
    double m_in = -1, m_out = -1; // marks, < 0: not set
    TimelineWidget *m_timelineView;
    QLabel *m_selectionLabel, *m_timelineLabel, *m_clipTitle;
    QSplitter *m_hSplit, *m_vSplit; // panel sizes
    QDialog *m_exportDialog;
    QPushButton *m_startExportBtn;
    QCheckBox *m_assemble;
    int m_parallelNow = 1; // exports at a time for the current run (chosen from the number of clips)
    int m_failed = 0;
    bool m_cancelled = false;
    QStringList m_parts; // clips written as hidden parts, to be joined in m_assembled
    QString m_assembled;
    QThread *m_joinThread = nullptr;
    QListWidget *m_rangeList;
    QLabel *m_timeLabel;

    QListWidget *m_files;
    QComboBox *m_resolution, *m_codec, *m_stabMode, *m_fps, *m_bitDepth, *m_audio;
    QSpinBox *m_bitrate;
    QDoubleSpinBox *m_smooth, *m_yaw, *m_pitch, *m_roll, *m_blend, *m_readout;
    QCheckBox *m_exposure, *m_hw, *m_proresKs, *m_aiFlow, *m_fusion, *m_closeSubjects;
    QLineEdit *m_outDir;
    MonitorView *m_preview;
    RangeSlider *m_time; // time slider, shows the parts to export
    QProgressBar *m_progress;
    QPlainTextEdit *m_log;
    QPushButton *m_exportBtn, *m_cancelBtn, *m_playBtn, *m_soundBtn;
    AudioPreview *m_sound; // sound of the monitor while it plays
    void setSound(bool on);
    void updateSoundToolTip(bool on);

    QOffscreenSurface *m_previewSurface;
    // Previews are rendered by one background thread, which keeps the clip open (Previewer). Only
    // the latest request is kept: a slider that moves faster than the rendering skips frames.
    struct PreviewRequest {
        ExportSettings settings;
        double seconds = 0;
        bool fast = false;
        quint64 serial = 0;
        bool play = false; // start playing from `seconds`; any later request stops the playback
    };
    void togglePlay();
    void startPlay(double from);
    void settingsChanged(); // a stabilisation / stitching setting changed: the monitor follows
    QTimer *m_settingsTimer;
    void setPlaying(bool playing);
    void showFrame(const PreviewFrame &frame, bool fast);
    std::atomic<bool> m_reframe{true}; // the monitor shows a reframed view: frames are rendered wider
    QCheckBox *m_reframeBox;
    bool m_playing = false;
    std::atomic<bool> m_frameShown{true}; // the window has displayed the last frame sent by the player
    QLabel *m_fpsLabel;
    std::thread m_previewThread;
    std::mutex m_previewMutex;
    std::condition_variable m_previewWake;
    std::optional<PreviewRequest> m_previewPending;
    bool m_previewQuit = false;
    quint64 m_previewSerial = 0, m_previewShown = 0;
    // exports in progress, each with its own thread, renderer and offscreen surface
    static constexpr int kMaxParallel = 4;
    struct Running {
        QThread *thread = nullptr;
        Exporter *exporter = nullptr;
        QOffscreenSurface *surface = nullptr;
        int done = 0, total = 0;
        double fps = 0;
    };
    QList<QOffscreenSurface *> m_exportSurfaces;
    QList<Running *> m_running;
    int m_finished = 0;
    int m_queueTotal = 0;
};

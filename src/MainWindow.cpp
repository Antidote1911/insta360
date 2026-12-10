#include "Language.h"
#include "MainWindow.h"
#include "AudioPreview.h"

#include <QApplication>
#include <QCheckBox>
#include <QCloseEvent>
#include <QComboBox>
#include <QDateTime>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QDoubleSpinBox>
#include <QDragEnterEvent>
#include <QElapsedTimer>
#include <QFileDialog>
#include <QFile>
#include <QFileInfo>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QLocale>
#include <QMessageBox>
#include <QMimeData>
#include <QMouseEvent>
#include <QWheelEvent>
#include <QOffscreenSurface>
#include <QPainter>
#include <QScrollArea>
#include <QScrollBar>
#include <QStyle>
#include <QStyleOptionSlider>
#include <QPlainTextEdit>
#include <QProgressBar>
#include <QPushButton>
#include <QSettings>
#include <QShortcut>
#include <QSlider>
#include <QSpinBox>
#include <QSplitter>
#include <QToolButton>
#include <QPixmap>
#include <QIcon>
#include <QThread>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <functional>

// Saved stabilisation / stitching choices. The group is new with the "test conditions" defaults:
// choices saved by earlier versions (top-level keys) are ignored, so the first start shows them.
static const char kProcessingGroup[] = "traitement1";

static QString timeText(double s)
{
    const int tenths = int(std::lround(std::max(0.0, s) * 10));
    return QStringLiteral("%1:%2.%3").arg(tenths / 600).arg(tenths / 10 % 60, 2, 10, QChar('0')).arg(tenths % 10);
}

// ---- look: a dark editing-suite interface (flat grey panels, thin separators, red accent)
namespace ui {
const QColor kBack(14, 14, 16);      // gaps between the panels
const QColor kPanel(40, 40, 46);
const QColor kBar(33, 33, 38);
const QColor kWell(22, 22, 25);      // viewer surround, timeline, fields
const QColor kText(200, 200, 204);
const QColor kDim(125, 125, 132);
const QColor kAccent(229, 73, 58);   // play head, export
const QColor kClip(74, 108, 145);
const QColor kClipTitle(52, 80, 112);

void applyTheme()
{
    qApp->setStyle("Fusion");
    QPalette p;
    p.setColor(QPalette::Window, kPanel);
    p.setColor(QPalette::WindowText, kText);
    p.setColor(QPalette::Base, kWell);
    p.setColor(QPalette::AlternateBase, QColor(30, 30, 34));
    p.setColor(QPalette::Text, QColor(214, 214, 218));
    p.setColor(QPalette::Button, QColor(58, 58, 66));
    p.setColor(QPalette::ButtonText, QColor(214, 214, 218));
    p.setColor(QPalette::Highlight, QColor(200, 69, 47));
    p.setColor(QPalette::HighlightedText, Qt::white);
    p.setColor(QPalette::ToolTipBase, QColor(18, 18, 20));
    p.setColor(QPalette::ToolTipText, QColor(220, 220, 224));
    p.setColor(QPalette::PlaceholderText, kDim);
    p.setColor(QPalette::Light, QColor(74, 74, 82));
    p.setColor(QPalette::Midlight, QColor(58, 58, 66));
    p.setColor(QPalette::Mid, QColor(30, 30, 34));
    p.setColor(QPalette::Dark, QColor(20, 20, 23));
    p.setColor(QPalette::Shadow, QColor(8, 8, 10));
    for (QPalette::ColorRole role : {QPalette::WindowText, QPalette::Text, QPalette::ButtonText})
        p.setColor(QPalette::Disabled, role, QColor(104, 104, 110));
    qApp->setPalette(p);
    qApp->setStyleSheet(QStringLiteral(R"(
        QWidget { font-size: 12px; }
        QWidget#root { background: #0e0e10; }
        QWidget#panel { background: #28282e; }
        QWidget#bar { background: #212126; }
        QWidget#well { background: #161619; }
        QLabel#brand { color: #f0f0f2; font-size: 14px; font-weight: 700; }
        QLabel#heading { color: #8c8c94; font-size: 11px; font-weight: 600; }
        QLabel#clipTitle { color: #d8d8dc; font-size: 13px; }
        QLabel#timecode { color: #e6e6ea; font-family: monospace; font-size: 14px; }
        QLabel#dim { color: #7d7d84; }
        QPushButton { background: #3a3a42; border: 1px solid #17171a; border-radius: 3px; padding: 4px 12px; color: #d6d6da; }
        QPushButton:hover { background: #474751; }
        QPushButton:pressed { background: #2c2c33; }
        QPushButton:disabled { background: #2e2e34; color: #68686e; }
        QPushButton#accent { background: #c8452f; border-color: #6e2415; color: white; font-weight: 600; padding: 5px 18px; }
        QPushButton#accent:hover { background: #de5239; }
        QPushButton#accent:disabled { background: #4a2e2a; color: #8a7a78; }
        QPushButton#tool { background: transparent; border: none; border-radius: 3px; padding: 4px; }
        QPushButton#tool:hover { background: #3a3a42; }
        QPushButton#tool:pressed { background: #1c1c20; }
        QToolButton#section { background: #2f2f36; border: none; border-top: 1px solid #1a1a1d; border-bottom: 1px solid #1a1a1d;
                              padding: 6px 8px; color: #dcdce0; font-weight: 600; }
        QToolButton#section:hover { background: #36363e; }
        QListWidget { background: #1f1f24; border: none; outline: none; }
        QListWidget::item { padding: 6px 8px; border-bottom: 1px solid #19191c; }
        QListWidget::item:selected { background: #3b4a5e; color: white; }
        QPlainTextEdit { background: #161619; border: none; color: #9a9aa2; font-family: monospace; font-size: 11px; }
        QProgressBar { background: #161619; border: none; text-align: center; color: #dcdce0; font-size: 11px; }
        QProgressBar::chunk { background: #8c3526; }
        QScrollArea { background: #28282e; border: none; }
        QScrollBar:vertical { background: #28282e; width: 10px; margin: 0; }
        QScrollBar::handle:vertical { background: #4c4c55; border-radius: 4px; min-height: 28px; margin: 1px; }
        QScrollBar::add-line:vertical, QScrollBar::sub-line:vertical { height: 0; }
        QScrollBar::add-page:vertical, QScrollBar::sub-page:vertical { background: transparent; }
        QSlider::groove:horizontal { height: 2px; background: #5a5a62; }
        QSlider::sub-page:horizontal { background: #9a9aa2; }
        QSlider::handle:horizontal { width: 10px; height: 10px; margin: -4px 0; border-radius: 5px; background: #c2c2c8; }
        QSlider::handle:horizontal:hover { background: white; }
        QSlider::handle:horizontal:disabled { background: #5a5a62; }
        QSplitter::handle { background: #0e0e10; }
        QSplitter::handle:hover { background: #c8452f; }
        QToolTip { background: #121214; color: #dcdce0; border: 1px solid #45454c; padding: 3px; }
    )"));
}

// Transport and marker symbols, drawn (the same on every system, whatever its fonts)
QIcon glyph(const QString &kind, const QColor &colour = QColor(206, 206, 210))
{
    const int size = 18, scale = 3;
    QPixmap pm(size * scale, size * scale);
    pm.fill(Qt::transparent);
    QPainter p(&pm);
    p.setRenderHint(QPainter::Antialiasing);
    p.scale(scale, scale);
    p.setPen(Qt::NoPen);
    p.setBrush(colour);
    auto tri = [&](double x0, double x1) { // triangle pointing from x0 to x1
        p.drawPolygon(QPolygonF({QPointF(x0, 3.5), QPointF(x0, 14.5), QPointF(x1, 9)}));
    };
    auto barAt = [&](double x, double w = 2) { p.drawRect(QRectF(x, 3.5, w, 11)); };
    if (kind == "play") tri(5, 15);
    else if (kind == "pause") { barAt(4.5, 3.2); barAt(10.3, 3.2); }
    else if (kind == "stop") p.drawRect(QRectF(4.5, 4.5, 9, 9));
    else if (kind == "first") { barAt(3); tri(14.5, 6); }
    else if (kind == "last") { barAt(13); tri(3.5, 12); }
    else if (kind == "back") { tri(12.5, 4); barAt(13.5, 1.6); }
    else if (kind == "forward") { tri(5.5, 14); barAt(2.9, 1.6); }
    else if (kind == "in" || kind == "out") {
        const bool in = kind == "in";
        p.drawRect(QRectF(in ? 5 : 11, 3, 2, 12));
        p.drawRect(QRectF(in ? 5 : 7, 3, 6, 2));
        p.drawRect(QRectF(in ? 5 : 7, 13, 6, 2));
    } else if (kind == "clear") {
        p.setPen(QPen(colour, 1.8, Qt::SolidLine, Qt::RoundCap));
        p.drawLine(QPointF(5, 5), QPointF(13, 13));
        p.drawLine(QPointF(13, 5), QPointF(5, 13));
    } else if (kind == "speaker" || kind == "speaker-off") {
        // loudspeaker: a box and its cone, then two sound waves, or a bar across when off
        p.drawPolygon(QPolygonF({QPointF(2.5, 6.8), QPointF(5.2, 6.8), QPointF(9, 3.5), QPointF(9, 14.5), QPointF(5.2, 11.2), QPointF(2.5, 11.2)}));
        p.setBrush(Qt::NoBrush);
        p.setPen(QPen(colour, 1.5, Qt::SolidLine, Qt::RoundCap));
        if (kind == "speaker") {
            p.drawArc(QRectF(8.2, 6.2, 5.6, 5.6), -50 * 16, 100 * 16);
            p.drawArc(QRectF(6.6, 3.6, 10.8, 10.8), -50 * 16, 100 * 16);
        } else {
            p.setPen(QPen(colour, 1.7, Qt::SolidLine, Qt::RoundCap));
            p.drawLine(QPointF(2.8, 15.2), QPointF(15.2, 2.8));
        }
    } else if (kind == "left") tri(12.5, 5);
    else if (kind == "right") tri(5.5, 13);
    p.end();
    pm.setDevicePixelRatio(scale);
    return QIcon(pm);
}
} // namespace ui

// The jog bar of the monitor: a thin track with a red play head, the selection (in / out marks)
// as a bright span between two brackets, and a pending "Entrée" as a single mark. A click or a
// drag anywhere moves the play head there.
class RangeSlider : public QSlider {
public:
    explicit RangeSlider(Qt::Orientation o, QWidget *parent = nullptr) : QSlider(o, parent)
    {
        setFixedHeight(30);
        setCursor(Qt::PointingHandCursor);
    }
    // spans and pendingIn in slider values; pendingIn < 0: none
    void setMarks(const QList<QPair<int, int>> &spans, int pendingIn)
    {
        m_spans = spans;
        m_pendingIn = pendingIn;
        update();
    }

protected:
    static constexpr int kMargin = 12;
    int xOf(int value) const
    {
        const double f = maximum() > minimum() ? double(std::clamp(value, minimum(), maximum()) - minimum()) / (maximum() - minimum()) : 0;
        return kMargin + int(std::lround(f * (width() - 2 * kMargin)));
    }
    int valueAt(int x) const
    {
        const double f = std::clamp(double(x - kMargin) / std::max(1, width() - 2 * kMargin), 0.0, 1.0);
        return minimum() + int(std::lround(f * (maximum() - minimum())));
    }
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.fillRect(rect(), ui::kPanel);
        const int y = height() - 9;
        p.fillRect(QRect(kMargin, y, width() - 2 * kMargin, 2), QColor(82, 82, 90));
        // end stops
        p.fillRect(QRect(kMargin - 3, y - 3, 3, 8), QColor(150, 150, 156));
        p.fillRect(QRect(width() - kMargin, y - 3, 3, 8), QColor(150, 150, 156));
        const QColor mark(226, 226, 230);
        for (const auto &part : m_spans) {
            const int x0 = xOf(part.first), x1 = std::max(xOf(part.second), x0 + 2);
            p.fillRect(QRect(x0, y - 1, x1 - x0, 4), mark);
            p.fillRect(QRect(x0, y - 7, 2, 14), mark);      // in bracket
            p.fillRect(QRect(x0, y - 7, 5, 2), mark);
            p.fillRect(QRect(x1 - 2, y - 7, 2, 14), mark);  // out bracket
            p.fillRect(QRect(x1 - 5, y - 7, 5, 2), mark);
        }
        if (m_pendingIn >= 0) {
            const int x0 = xOf(m_pendingIn);
            p.fillRect(QRect(x0, y - 7, 2, 14), mark);
            p.fillRect(QRect(x0, y - 7, 5, 2), mark);
        }
        // play head
        const int x = xOf(value());
        p.setRenderHint(QPainter::Antialiasing);
        p.setPen(Qt::NoPen);
        p.setBrush(isEnabled() ? ui::kAccent : QColor(110, 110, 116));
        p.drawRect(QRectF(x - 0.75, 6, 1.5, height() - 8));
        p.drawPolygon(QPolygonF({QPointF(x - 5, 2), QPointF(x + 5, 2), QPointF(x + 5, 8), QPointF(x, 13), QPointF(x - 5, 8)}));
    }
    void mousePressEvent(QMouseEvent *e) override
    {
        if (e->button() != Qt::LeftButton) return;
        setSliderDown(true);
        setValue(valueAt(e->pos().x()));
    }
    void mouseMoveEvent(QMouseEvent *e) override
    {
        if (isSliderDown()) setValue(valueAt(e->pos().x()));
    }
    void mouseReleaseEvent(QMouseEvent *e) override
    {
        if (e->button() == Qt::LeftButton) setSliderDown(false);
    }

private:
    QList<QPair<int, int>> m_spans;
    int m_pendingIn = -1;
};

// The monitor. It shows the equirectangular frame either whole, or reframed: an ordinary camera
// view cut out of the sphere (as Reframe360 does in Resolve), steered with the mouse. The view
// is only a way to look at the frame: the export stays a full 360 video.
class MonitorView : public QWidget {
public:
    static constexpr double kDefaultFov = 100; // horizontal field of view, degrees
    explicit MonitorView(QWidget *parent = nullptr) : QWidget(parent)
    {
        setMinimumSize(480, 250);
    }
    void setFrame(const PreviewFrame &frame, bool fast)
    {
        m_frame = frame;
        m_fast = fast;
        update();
    }
    void setReframe(bool on) { m_reframe = on; update(); }
    void resetView() { setView(0, 0, kDefaultFov); }
    void setText(const QString &text) { m_text = text; update(); }
    void setView(double yaw, double pitch, double fov)
    {
        m_yaw = std::remainder(yaw, 360.0);
        m_pitch = std::clamp(pitch, -90.0, 90.0);
        m_fov = std::clamp(fov, 20.0, 150.0);
        update();
        if (onViewChanged) onViewChanged();
    }
    double yaw() const { return m_yaw; }
    double pitch() const { return m_pitch; }
    double fov() const { return m_fov; }
    std::function<void()> onViewChanged; // direction or field of view changed

    // The picture: a 16:9 frame (reframed view) or 2:1 (whole 360 image), centred in the surround
    QRect viewRect() const
    {
        const double aspect = m_reframe ? 16.0 / 9.0 : 2.0;
        int w = width(), h = int(std::lround(w / aspect));
        if (h > height()) { h = height(); w = int(std::lround(h * aspect)); }
        return QRect((width() - w) / 2, (height() - h) / 2, w, h);
    }

protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.fillRect(rect(), ui::kWell);
        const QRect view = viewRect();
        if (m_frame.isNull()) {
            p.fillRect(view, Qt::black);
            p.setPen(ui::kDim);
            p.drawText(rect(), Qt::AlignCenter, m_text);
            return;
        }
        if (!m_reframe) {
            p.drawImage(view.topLeft(), m_frame.toImage().scaled(view.size(), Qt::IgnoreAspectRatio,
                                                                 m_fast ? Qt::FastTransformation : Qt::SmoothTransformation));
            return;
        }
        p.drawImage(view.topLeft(), reframed(view.size()));
    }

    // direction of a point of the picture (pixels from its top left corner, picture of w x h),
    // as longitude / latitude on the sphere (radians)
    void direction(double px, double py, int w, int h, double &lon, double &lat) const
    {
        const double t = std::tan(m_fov * M_PI / 360.0);
        const double x = (2 * (px + 0.5) / w - 1) * t, y = (1 - 2 * (py + 0.5) / h) * t * h / w;
        const double cp = std::cos(m_pitch * M_PI / 180), sp = std::sin(m_pitch * M_PI / 180);
        const double cy = std::cos(m_yaw * M_PI / 180), sy = std::sin(m_yaw * M_PI / 180);
        const double ry = y * cp + sp, rz = -y * sp + cp;  // pitch: around the horizontal axis
        const double dx = x * cy + rz * sy, dz = -x * sy + rz * cy; // yaw: around the vertical axis
        lon = std::atan2(dx, dz);
        lat = std::atan2(ry, std::hypot(dx, dz));
    }

    QImage reframed(const QSize &size)
    {
        const int w = size.width(), h = size.height(), sw = m_frame.width, sh = m_frame.height;
        // where each pixel of the view reads the frame (1/256 pixel), kept while the view does not change
        if (m_mapW != w || m_mapH != h || m_mapSw != sw || m_mapSh != sh || m_mapYaw != m_yaw || m_mapPitch != m_pitch || m_mapFov != m_fov) {
            m_map.resize(size_t(w) * h * 2);
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x) {
                    double lon, lat;
                    direction(x, y, w, h, lon, lat);
                    const double sx = (lon / (2 * M_PI) + 0.5) * sw - 0.5, sy = (0.5 - lat / M_PI) * sh - 0.5;
                    m_map[(size_t(y) * w + x) * 2] = int(std::lround(sx * 256));
                    m_map[(size_t(y) * w + x) * 2 + 1] = int(std::lround(std::clamp(sy, 0.0, sh - 1.0) * 256));
                }
            m_mapW = w; m_mapH = h; m_mapSw = sw; m_mapSh = sh; m_mapYaw = m_yaw; m_mapPitch = m_pitch; m_mapFov = m_fov;
        }
        QImage out(w, h, QImage::Format_RGB32);
        const uint8_t *planes = m_frame.planes->data();
        const size_t plane = size_t(sw) * sh;
        const int wrap = sw * 256;
        for (int y = 0; y < h; ++y) {
            QRgb *line = reinterpret_cast<QRgb *>(out.scanLine(y));
            const int *map = m_map.data() + size_t(y) * w * 2;
            for (int x = 0; x < w; ++x) {
                const int fx = ((map[2 * x] % wrap) + wrap) % wrap, fy = map[2 * x + 1];
                const int x0 = fx >> 8, y0 = fy >> 8, x1 = x0 + 1 == sw ? 0 : x0 + 1, y1 = std::min(y0 + 1, sh - 1);
                const int ax = fx & 255, ay = fy & 255;
                const int w00 = (256 - ax) * (256 - ay), w10 = ax * (256 - ay), w01 = (256 - ax) * ay, w11 = ax * ay;
                const size_t i00 = size_t(y0) * sw + x0, i10 = size_t(y0) * sw + x1, i01 = size_t(y1) * sw + x0, i11 = size_t(y1) * sw + x1;
                int c[3];
                for (int k = 0; k < 3; ++k) {
                    const uint8_t *s = planes + plane * k;
                    c[k] = (s[i00] * w00 + s[i10] * w10 + s[i01] * w01 + s[i11] * w11 + 32768) >> 16;
                }
                const int luma = 298 * (c[0] - 16), u = c[1] - 128, v = c[2] - 128; // BT.709, limited range
                line[x] = qRgb(std::clamp((luma + 459 * v + 128) >> 8, 0, 255),
                               std::clamp((luma - 55 * u - 136 * v + 128) >> 8, 0, 255),
                               std::clamp((luma + 541 * u + 128) >> 8, 0, 255));
            }
        }
        return out;
    }

    void mousePressEvent(QMouseEvent *e) override
    {
        m_press = m_last = e->pos();
        m_moved = false;
    }
    void mouseMoveEvent(QMouseEvent *e) override
    {
        if (!m_reframe || !(e->buttons() & Qt::LeftButton)) return;
        if ((e->pos() - m_press).manhattanLength() > 3) m_moved = true;
        if (!m_moved) return;
        // the scene follows the hand: as many degrees as the pointer crosses
        const double perPixel = m_fov / std::max(1, viewRect().width());
        const QPoint from = m_last;
        m_last = e->pos();
        setView(m_yaw - (e->pos().x() - from.x()) * perPixel, m_pitch + (e->pos().y() - from.y()) * perPixel, m_fov);
    }
    void mouseReleaseEvent(QMouseEvent *e) override
    {
        if (!m_reframe || m_moved || e->button() != Qt::LeftButton || m_frame.isNull()) return;
        const QRect view = viewRect();
        if (!view.contains(e->pos())) return;
        double lon, lat; // a plain click: this point becomes the centre of the view
        direction(e->pos().x() - view.left(), e->pos().y() - view.top(), view.width(), view.height(), lon, lat);
        setView(lon * 180 / M_PI, lat * 180 / M_PI, m_fov);
    }
    void mouseDoubleClickEvent(QMouseEvent *) override
    {
        if (m_reframe) resetView();
    }
    void wheelEvent(QWheelEvent *e) override
    {
        if (!m_reframe) return;
        setView(m_yaw, m_pitch, m_fov - e->angleDelta().y() / 120.0 * 5.0); // one notch: 5 degrees
    }

private:
    PreviewFrame m_frame;
    bool m_fast = false, m_reframe = true, m_moved = false;
    double m_yaw = 0, m_pitch = 0, m_fov = kDefaultFov;
    QString m_text;
    QPoint m_press, m_last;
    std::vector<int> m_map;
    int m_mapW = 0, m_mapH = 0, m_mapSw = 0, m_mapSh = 0;
    double m_mapYaw = 0, m_mapPitch = 0, m_mapFov = 0;
};

// The timeline: a track header, a time ruler, and the clips to export in order, as blocks whose
// width follows their duration.
class TimelineWidget : public QWidget {
public:
    struct Item { QString name; double seconds; };
    std::function<void(int)> onActivated; // double click
    explicit TimelineWidget(QWidget *parent = nullptr) : QWidget(parent)
    {
        setMinimumHeight(88);
    }
    void setItems(const QList<Item> &items, int selected)
    {
        m_items = items;
        m_selected = items.isEmpty() ? -1 : std::clamp(selected, 0, int(items.size()) - 1);
        update();
    }
    int selected() const { return m_selected; }

protected:
    static constexpr int kHeader = 150, kRuler = 24;
    QRect track() const { return QRect(kHeader + 1, kRuler + 1, width() - kHeader - 1, height() - kRuler - 1); }
    double total() const
    {
        double t = 0;
        for (const Item &i : m_items) t += std::max(0.1, i.seconds);
        return t;
    }
    QList<QRect> rects() const
    {
        QList<QRect> out;
        if (m_items.isEmpty()) return out;
        const QRect tr = track().adjusted(0, 6, -8, -8);
        const double scale = tr.width() / total();
        double x = tr.left();
        for (const Item &i : m_items) {
            const double w = std::max(0.1, i.seconds) * scale;
            out << QRect(int(std::lround(x)), tr.top(), std::max(3, int(std::lround(x + w)) - int(std::lround(x)) - 1), tr.height());
            x += w;
        }
        return out;
    }
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.fillRect(rect(), ui::kBack);
        const QRect head(0, kRuler + 1, kHeader, height() - kRuler - 1), corner(0, 0, kHeader, kRuler);
        const QRect ruler(kHeader + 1, 0, width() - kHeader - 1, kRuler), tr = track();
        p.fillRect(corner, ui::kPanel);
        p.fillRect(head, ui::kPanel);
        p.fillRect(ruler, ui::kBar);
        p.fillRect(tr, QColor(30, 30, 34));

        // total duration, as the timecode of an editing timeline
        const double sum = m_items.isEmpty() ? 0 : total();
        QFont mono("monospace");
        mono.setPixelSize(15);
        p.setFont(mono);
        p.setPen(QColor(230, 230, 234));
        p.drawText(corner, Qt::AlignCenter, timeText(sum));
        p.setFont(font());

        // track header
        p.fillRect(QRect(0, head.top(), 3, head.height()), ui::kClip);
        const QRect badge(14, head.top() + 10, 30, 18);
        p.setPen(QColor(150, 70, 62));
        p.setBrush(QColor(60, 36, 36));
        p.drawRoundedRect(badge, 3, 3);
        p.setPen(QColor(232, 150, 140));
        p.drawText(badge, Qt::AlignCenter, "V1");
        p.setPen(ui::kText);
        p.drawText(QRect(54, head.top() + 8, kHeader - 58, 20), Qt::AlignLeft | Qt::AlignVCenter, Language::tr("360 video"));
        p.setPen(ui::kDim);
        p.drawText(QRect(14, head.top() + 36, kHeader - 18, 18), Qt::AlignLeft | Qt::AlignVCenter,
                   m_items.isEmpty() ? Language::tr("No clips") : QStringLiteral("%1 clip%2").arg(m_items.size()).arg(m_items.size() > 1 ? "s" : ""));

        if (m_items.isEmpty()) {
            p.setPen(ui::kDim);
            p.drawText(tr, Qt::AlignCenter, Language::tr("Empty timeline: selected videos will be exported in full"));
            return;
        }
        // ruler: a label every "nice" step, small ticks in between
        const QRect inner = tr.adjusted(0, 0, -8, 0);
        const double scale = inner.width() / sum;
        double step = 1;
        for (double c : {1.0, 2.0, 5.0, 10.0, 15.0, 30.0, 60.0, 120.0, 300.0, 600.0, 900.0, 1800.0, 3600.0}) {
            step = c;
            if (c * scale >= 90) break;
        }
        QFont small = font();
        small.setPixelSize(10);
        p.setFont(small);
        for (int k = 0; k * step / 5 <= sum; ++k) {
            const int x = inner.left() + int(std::lround(k * step / 5 * scale));
            const bool major = k % 5 == 0;
            p.fillRect(QRect(x, major ? ruler.bottom() - 9 : ruler.bottom() - 4, 1, major ? 10 : 5), QColor(96, 96, 104));
            if (major) {
                p.setPen(ui::kDim);
                p.drawText(QRect(x + 4, 2, 80, 12), Qt::AlignLeft | Qt::AlignVCenter, timeText(k * step / 5).chopped(2));
            }
        }
        p.setFont(font());
        // clips
        const QList<QRect> r = rects();
        for (int i = 0; i < r.size(); ++i) {
            const bool sel = i == m_selected;
            const QRect title(r[i].left(), r[i].bottom() - 18, r[i].width(), 19);
            p.fillRect(r[i], ui::kClip);
            p.fillRect(title, ui::kClipTitle);
            p.setPen(QColor(236, 236, 240));
            const QRect text = title.adjusted(6, 0, -4, 0);
            if (text.width() > 20)
                p.drawText(text, Qt::AlignLeft | Qt::AlignVCenter, p.fontMetrics().elidedText(
                    QStringLiteral("%1   %2").arg(m_items[i].name, timeText(m_items[i].seconds)), Qt::ElideMiddle, text.width()));
            const QRect body = r[i].adjusted(6, 4, -4, -20);
            if (body.width() > 14) {
                QFont big = font();
                big.setPixelSize(16);
                big.setBold(true);
                p.setFont(big);
                p.setPen(QColor(255, 255, 255, 110));
                p.drawText(body, Qt::AlignLeft | Qt::AlignVCenter, QString::number(i + 1));
                p.setFont(font());
            }
            if (sel) {
                p.setPen(QPen(ui::kAccent, 2));
                p.setBrush(Qt::NoBrush);
                p.drawRect(r[i].adjusted(1, 1, -1, -1));
            }
        }
    }
    int itemAt(const QPoint &pos) const
    {
        const QList<QRect> r = rects();
        for (int i = 0; i < r.size(); ++i)
            if (r[i].contains(pos)) return i;
        return -1;
    }
    void mousePressEvent(QMouseEvent *e) override
    {
        if (const int i = itemAt(e->pos()); i >= 0) { m_selected = i; update(); }
    }
    void mouseDoubleClickEvent(QMouseEvent *e) override
    {
        if (const int i = itemAt(e->pos()); i >= 0 && onActivated) onActivated(i);
    }

private:
    QList<Item> m_items;
    int m_selected = -1;
};

MainWindow::MainWindow(Language &language, QWidget *parent) : QMainWindow(parent)
{
    setAcceptDrops(true);

    m_previewSurface = new QOffscreenSurface(nullptr, this);
    m_previewSurface->create();
    m_previewThread = std::thread([this] {
        Previewer previewer(m_previewSurface);
        bool playing = false;
        quint64 playSerial = 0;
        QString playFile;
        QElapsedTimer clock;     // since the playback started
        double firstSeconds = 0; // clip time of its first frame
        std::deque<qint64> shown; // times of the last frames, for the frame rate
        for (;;) {
            std::optional<PreviewRequest> request;
            {
                std::unique_lock lock(m_previewMutex);
                m_previewWake.wait(lock, [&] { return m_previewPending || m_previewQuit || playing; });
                if (m_previewQuit) return;
                request = m_previewPending;
                m_previewPending.reset();
            }
            QString error;
            if (request && request->play) {
                playing = previewer.start(request->settings, request->seconds, false, &error);
                playSerial = request->serial;
                playFile = request->settings.input;
                shown.clear();
                clock.invalidate();
                if (!playing)
                    QMetaObject::invokeMethod(this, [this, error] { setPlaying(false); appendLog(Language::tr("Playback: ") + error); }, Qt::QueuedConnection);
                continue;
            }
            if (request) { // single frame: also stops a playback
                playing = false;
                const PreviewRequest r = *request;
                // a reframed view enlarges a part of the frame: it needs a wider one
                const int width = m_reframe ? (r.fast ? 2560 : 3840) : (r.fast ? 1280 : 1920);
                const PreviewFrame image = previewer.renderFrame(r.settings, r.seconds, width, r.fast, &error);
                QMetaObject::invokeMethod(this, [this, image, error, r] {
                    auto *item = m_files->currentItem();
                    if (r.serial < m_previewShown || !item || item->text() != r.settings.input) return;
                    m_previewShown = r.serial;
                    if (image.isNull()) {
                        if (!r.fast) appendLog(Language::tr("Preview: ") + error);
                        return;
                    }
                    showFrame(image, r.fast);
                }, Qt::QueuedConnection);
                continue;
            }
            // playback: next frame, shown at its time in the clip (or as fast as possible when
            // the rendering is slower than the clip)
            double seconds = 0;
            const PreviewFrame image = previewer.nextFrame(m_reframe ? 3840 : 1280, &seconds, &error);
            if (image.isNull()) {
                playing = false;
                QMetaObject::invokeMethod(this, [this, error, playSerial] {
                    if (playSerial < m_previewShown) return;
                    setPlaying(false);
                    if (!error.isEmpty()) appendLog(Language::tr("Playback: ") + error);
                }, Qt::QueuedConnection);
                continue;
            }
            // the sound follows the clock of the picture: (re)started from the clip time of this frame
            auto syncSound = [&] {
                QElapsedTimer since;
                since.start();
                QMetaObject::invokeMethod(this, [this, seconds, since, playSerial, playFile] {
                    auto *item = m_files->currentItem();
                    if (!m_playing || playSerial < m_previewShown || !item || item->text() != playFile) return;
                    m_sound->play(playFile, seconds + since.nsecsElapsed() / 1e9);
                }, Qt::QueuedConnection);
            };
            if (!clock.isValid()) {
                clock.start();
                firstSeconds = seconds;
                syncSound();
            }
            const qint64 due = qint64((seconds - firstSeconds) * 1000);
            if (due > clock.elapsed()) {
                std::unique_lock lock(m_previewMutex); // wakes up at once for a new request
                m_previewWake.wait_for(lock, std::chrono::milliseconds(due - clock.elapsed()),
                                       [&] { return m_previewPending || m_previewQuit; });
            } else if (clock.elapsed() - due > 500) { // late: the clip time restarts from here
                clock.restart();
                firstSeconds = seconds;
                syncSound();
            }
            const qint64 now = QDateTime::currentMSecsSinceEpoch();
            shown.push_back(now);
            while (shown.size() > 1 && now - shown.front() > 1000) shown.pop_front();
            const double fps = shown.size() > 1 ? (shown.size() - 1) * 1000.0 / std::max<qint64>(1, now - shown.front()) : 0;
            if (!m_frameShown.exchange(false)) continue; // the window is still busy with the previous frame
            QMetaObject::invokeMethod(this, [this, image, seconds, fps, playSerial, playFile] {
                m_frameShown = true;
                auto *item = m_files->currentItem();
                if (!m_playing || playSerial < m_previewShown || !item || item->text() != playFile) return;
                showFrame(image, true);
                {
                    const QSignalBlocker blocker(m_time); // following the playback is not a move by the user
                    m_time->setValue(int(std::lround(seconds * 10)));
                }
                m_timeLabel->setText(timeText(seconds) + " / " + timeText(m_duration));
                m_fpsLabel->setText(Language::tr("%1 fps").arg(fps, 0, 'f', 1));
            }, Qt::QueuedConnection);
        }
    });
    for (int i = 0; i < kMaxParallel; ++i) {
        m_exportSurfaces << new QOffscreenSurface(nullptr, this);
        m_exportSurfaces.last()->create();
    }

    ui::applyTheme();
    resize(1500, 900);
    auto *central = new QWidget;
    central->setObjectName("root");
    auto *root = new QVBoxLayout(central);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(1); // the dark background shows through as separators
    auto panel = [](const char *name) {
        auto *w = new QWidget;
        w->setObjectName(name);
        w->setAttribute(Qt::WA_StyledBackground);
        return w;
    };
    auto heading = [&language](const char *text) {
        auto *l = new QLabel;
        language.onChange(l, [l, text] { l->setText(Language::tr(text).toUpper()); });
        l->setObjectName("heading");
        return l;
    };
    auto tool = [&language](const QString &icon, const char *tip) {
        auto *b = new QPushButton;
        b->setObjectName("tool");
        b->setIcon(ui::glyph(icon));
        b->setIconSize(QSize(18, 18));
        language.onChange(b, [b, tip] { b->setToolTip(Language::tr(tip)); });
        b->setFocusPolicy(Qt::NoFocus);
        return b;
    };

    // ---- top bar: name, current file, export
    auto *top = panel("bar");
    auto *topRow = new QHBoxLayout(top);
    topRow->setContentsMargins(12, 6, 10, 6);
    auto *brand = new QLabel("insv360");
    brand->setObjectName("brand");
    auto *brandSub = new QLabel;
    brandSub->setObjectName("dim");
    m_clipTitle = new QLabel;
    m_clipTitle->setObjectName("clipTitle");
    m_clipTitle->setAlignment(Qt::AlignCenter);
    m_cancelBtn = new QPushButton;
    m_cancelBtn->setEnabled(false);
    m_exportBtn = new QPushButton;
    m_exportBtn->setObjectName("accent");
    auto *topLeft = new QHBoxLayout, *topRight = new QHBoxLayout;
    topLeft->addWidget(brand);
    topLeft->addSpacing(8);
    topLeft->addWidget(brandSub);
    topLeft->addStretch();
    topRight->addStretch();
    auto *languageLabel = new QLabel;
    auto *languageBox = new QComboBox;
    languageBox->setObjectName("languageSelector");
    languageBox->addItem("English", "en");
    languageBox->addItem("Français", "fr");
    languageBox->setCurrentIndex(language.isFrench() ? 1 : 0);
    languageLabel->setBuddy(languageBox);
    connect(languageBox, &QComboBox::currentIndexChanged, this, [&language, languageBox] {
        language.setFrench(languageBox->currentData() == "fr");
    });
    topRight->addWidget(languageLabel);
    topRight->addWidget(languageBox);
    topRight->addWidget(m_cancelBtn);
    topRight->addWidget(m_exportBtn);
    topRow->addLayout(topLeft, 1);
    topRow->addWidget(m_clipTitle, 2);
    topRow->addLayout(topRight, 1);
    root->addWidget(top);

    // the panels are resized by dragging the bars between them
    m_vSplit = new QSplitter(Qt::Vertical);
    m_hSplit = new QSplitter(Qt::Horizontal);
    auto *middle = m_hSplit;
    for (QSplitter *split : {m_vSplit, m_hSplit}) {
        split->setHandleWidth(5);
        split->setChildrenCollapsible(false);
    }
    m_vSplit->addWidget(m_hSplit);
    root->addWidget(m_vSplit, 1);

    // ---- left: media
    auto *media = panel("panel");
    media->setMinimumWidth(170);
    auto *ml = new QVBoxLayout(media);
    ml->setContentsMargins(0, 8, 0, 8);
    auto *mediaHead = heading(QT_TRANSLATE_NOOP("Language", "Media"));
    mediaHead->setContentsMargins(10, 0, 0, 0);
    ml->addWidget(mediaHead);
    m_files = new QListWidget;
    m_files->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_files->setTextElideMode(Qt::ElideLeft);
    m_files->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    ml->addWidget(m_files, 1);
    auto *fbtn = new QHBoxLayout;
    fbtn->setContentsMargins(8, 0, 8, 0);
    auto *addBtn = new QPushButton;
    auto *rmBtn = new QPushButton;
    fbtn->addWidget(addBtn);
    fbtn->addWidget(rmBtn);
    ml->addLayout(fbtn);
    middle->addWidget(media);

    // ---- centre: the monitor
    auto *viewer = panel("panel");
    auto *vl = new QVBoxLayout(viewer);
    vl->setContentsMargins(0, 0, 0, 0);
    vl->setSpacing(0);
    auto *viewHead = panel("bar");
    auto *vh = new QHBoxLayout(viewHead);
    vh->setContentsMargins(10, 4, 10, 4);
    m_reframeBox = new QCheckBox;
    m_reframeBox->setChecked(true);
    auto *viewInfo = new QLabel;
    viewInfo->setObjectName("dim");
    m_fpsLabel = new QLabel;
    m_fpsLabel->setObjectName("dim");
    m_fpsLabel->setMinimumWidth(64);
    m_fpsLabel->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    m_timeLabel = new QLabel;
    m_timeLabel->setObjectName("timecode");
    vh->addWidget(m_reframeBox);
    vh->addSpacing(12);
    vh->addWidget(viewInfo);
    vh->addStretch();
    vh->addWidget(m_fpsLabel);
    vh->addSpacing(12);
    vh->addWidget(m_timeLabel);
    vl->addWidget(viewHead);
    m_preview = new MonitorView;
    vl->addWidget(m_preview, 1);
    m_time = new RangeSlider(Qt::Horizontal);
    m_time->setRange(0, 1000);
    vl->addWidget(m_time);
    // transport: marks on the left, playback in the middle, "to the timeline" on the right
    auto *transport = new QHBoxLayout;
    transport->setContentsMargins(10, 2, 10, 8);
    auto *inBtn = tool("in", QT_TRANSLATE_NOOP("Language", "Mark the start of the selection at the playhead (I)"));
    auto *outBtn2 = tool("out", QT_TRANSLATE_NOOP("Language", "Mark the end of the selection at the playhead (O)"));
    auto *clearMarks = tool("clear", QT_TRANSLATE_NOOP("Language", "Clear the in and out marks"));
    m_selectionLabel = new QLabel;
    m_selectionLabel->setObjectName("dim");
    m_selectionLabel->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred); // (keeps the transport centred)
    auto *marks = new QHBoxLayout;
    marks->setSpacing(2);
    marks->addWidget(inBtn);
    marks->addWidget(outBtn2);
    marks->addWidget(clearMarks);
    marks->addSpacing(8);
    marks->addWidget(m_selectionLabel, 1);
    auto *toStart = tool("first", QT_TRANSLATE_NOOP("Language", "Go to the start"));
    auto *stepBack = tool("back", QT_TRANSLATE_NOOP("Language", "Step back 0.1 s (Left arrow)"));
    auto *stopBtn = tool("stop", QT_TRANSLATE_NOOP("Language", "Stop and return to the start of the selection"));
    m_playBtn = tool("play", QT_TRANSLATE_NOOP("Language", "Play / pause (Space)"));
    m_playBtn->setIconSize(QSize(22, 22));
    auto *stepFwd = tool("forward", QT_TRANSLATE_NOOP("Language", "Step forward 0.1 s (Right arrow)"));
    auto *toEnd = tool("last", QT_TRANSLATE_NOOP("Language", "Go to the end"));
    m_soundBtn = tool("speaker", QT_TRANSLATE_NOOP("Language", "Toggle preview audio"));
    m_soundBtn->setCheckable(true);
    auto *play = new QHBoxLayout;
    play->setSpacing(6);
    for (QPushButton *b : {toStart, stepBack, stopBtn, m_playBtn, stepFwd, toEnd}) play->addWidget(b);
    play->addSpacing(10);
    play->addWidget(m_soundBtn);
    auto *addClip = new QPushButton;
    auto *send = new QHBoxLayout;
    send->addStretch();
    send->addWidget(addClip);
    transport->addLayout(marks, 1);
    transport->addLayout(play);
    transport->addLayout(send, 1);
    vl->addLayout(transport);
    middle->addWidget(viewer);
    connect(toStart, &QPushButton::clicked, this, [this] { m_time->setValue(m_time->minimum()); });
    connect(toEnd, &QPushButton::clicked, this, [this] { m_time->setValue(m_time->maximum()); });
    connect(stepBack, &QPushButton::clicked, this, [this] { m_time->setValue(m_time->value() - 1); });
    connect(stepFwd, &QPushButton::clicked, this, [this] { m_time->setValue(m_time->value() + 1); });
    connect(stopBtn, &QPushButton::clicked, this, [this] {
        const int to = m_in >= 0 ? int(std::lround(m_in * 10)) : m_time->minimum();
        if (m_time->value() != to) m_time->setValue(to); // (stops the playback)
        else if (m_playing) togglePlay();
    });

    // ---- right: the inspector, in sections that fold
    auto *inspector = panel("panel");
    inspector->setMinimumWidth(340);
    auto *il = new QVBoxLayout(inspector);
    il->setContentsMargins(0, 8, 0, 0);
    il->setSpacing(6);
    auto *inspectorHead = heading(QT_TRANSLATE_NOOP("Language", "Inspector"));
    inspectorHead->setContentsMargins(10, 0, 0, 0);
    il->addWidget(inspectorHead);
    auto *left = new QVBoxLayout; // (the sections)
    left->setContentsMargins(0, 0, 0, 0);
    left->setSpacing(0);
    auto form = [] {
        auto *f = new QFormLayout;
        f->setContentsMargins(12, 8, 12, 12);
        f->setHorizontalSpacing(10);
        f->setVerticalSpacing(7);
        f->setLabelAlignment(Qt::AlignRight | Qt::AlignVCenter);
        f->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
        return f;
    };
    auto section = [left, &language](const char *title, QLayout *content, bool open = true) {
        auto *head = new QToolButton;
        head->setObjectName("section");
        language.onChange(head, [head, title] { head->setText(Language::tr(title)); });
        head->setCheckable(true);
        head->setChecked(open);
        head->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
        head->setArrowType(open ? Qt::DownArrow : Qt::RightArrow);
        head->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        head->setFocusPolicy(Qt::NoFocus);
        auto *body = new QWidget;
        body->setLayout(content);
        body->setVisible(open);
        QObject::connect(head, &QToolButton::toggled, body, [head, body](bool on) {
            body->setVisible(on);
            head->setArrowType(on ? Qt::DownArrow : Qt::RightArrow);
        });
        left->addWidget(head);
        left->addWidget(body);
    };
    // a value as a slider followed by its field
    auto sliderRow = [](QDoubleSpinBox *box) {
        auto *row = new QWidget;
        auto *h = new QHBoxLayout(row);
        h->setContentsMargins(0, 0, 0, 0);
        h->setSpacing(10);
        auto *slider = new QSlider(Qt::Horizontal);
        const double k = std::pow(10.0, box->decimals());
        slider->setRange(int(std::lround(box->minimum() * k)), int(std::lround(box->maximum() * k)));
        slider->setValue(int(std::lround(box->value() * k)));
        slider->setFocusPolicy(Qt::NoFocus);
        box->setButtonSymbols(QAbstractSpinBox::NoButtons);
        box->setAlignment(Qt::AlignCenter);
        box->setFixedWidth(76);
        QObject::connect(slider, &QSlider::valueChanged, box, [box, k](int v) { box->setValue(v / k); });
        QObject::connect(box, &QDoubleSpinBox::valueChanged, slider, [slider, k](double v) {
            const QSignalBlocker blocker(slider);
            slider->setValue(int(std::lround(v * k)));
        });
        QObject::connect(box, &QDoubleSpinBox::valueChanged, slider, [slider, box] { slider->setEnabled(box->isEnabled()); });
        h->addWidget(slider, 1);
        h->addWidget(box);
        return row;
    };
    auto mkAngle = [](double lo, double hi) {
        auto *s = new QDoubleSpinBox;
        s->setRange(lo, hi);
        s->setSuffix(" °");
        s->setDecimals(1);
        return s;
    };

    auto addField = [&language](QFormLayout *layout, const char *title, auto *field) {
        auto *label = new QLabel;
        layout->addRow(label, field);
        language.onChange(label, [label, title] { label->setText(Language::tr(title)); });
    };
    auto addChoice = [&language](QComboBox *box, const char *title, const QVariant &value) {
        const int index = box->count();
        box->addItem(QString(), value);
        language.onChange(box, [box, index, title] { box->setItemText(index, Language::tr(title)); });
    };

    // the view of the monitor (reframed view)
    auto *viewForm = form();
    auto *viewYaw = mkAngle(-180, 180), *viewPitch = mkAngle(-90, 90), *viewFov = mkAngle(20, 150);
    viewFov->setValue(MonitorView::kDefaultFov);
    addField(viewForm, QT_TRANSLATE_NOOP("Language", "Heading"), sliderRow(viewYaw));
    addField(viewForm, QT_TRANSLATE_NOOP("Language", "Pitch"), sliderRow(viewPitch));
    addField(viewForm, QT_TRANSLATE_NOOP("Language", "Field of view"), sliderRow(viewFov));
    auto *resetView = new QPushButton;
    viewForm->addRow(QString(), resetView);
    section(QT_TRANSLATE_NOOP("Language", "Monitor view"), viewForm);
    auto pushView = [this, viewYaw, viewPitch, viewFov] { m_preview->setView(viewYaw->value(), viewPitch->value(), viewFov->value()); };
    for (QDoubleSpinBox *box : {viewYaw, viewPitch, viewFov}) connect(box, &QDoubleSpinBox::valueChanged, this, pushView);
    m_preview->onViewChanged = [this, viewYaw, viewPitch, viewFov, viewInfo] {
        const QSignalBlocker a(viewYaw), b(viewPitch), c(viewFov);
        viewYaw->setValue(m_preview->yaw());
        viewPitch->setValue(m_preview->pitch());
        viewFov->setValue(m_preview->fov());
        for (QDoubleSpinBox *box : {viewYaw, viewPitch, viewFov}) // (blocked: the sliders follow by hand)
            if (auto *slider = box->parentWidget()->findChild<QSlider *>()) {
                const QSignalBlocker blocker(slider);
                slider->setValue(int(std::lround(box->value() * 10)));
            }
        viewInfo->setText(Language::tr("heading %1°   pitch %2°   FOV %3°")
                              .arg(m_preview->yaw(), 0, 'f', 0).arg(m_preview->pitch(), 0, 'f', 0).arg(m_preview->fov(), 0, 'f', 0));
    };
    m_preview->onViewChanged();
    connect(resetView, &QPushButton::clicked, this, [this] { m_preview->resetView(); });
    connect(m_reframeBox, &QCheckBox::toggled, this, [this, resetView, viewYaw, viewPitch, viewFov, viewInfo](bool on) {
        m_reframe = on;
        m_preview->setReframe(on);
        resetView->setEnabled(on);
        viewInfo->setVisible(on);
        for (QDoubleSpinBox *box : {viewYaw, viewPitch, viewFov}) box->parentWidget()->setEnabled(on);
        if (!m_playing) updatePreview(); // the two modes do not use the same frame size
    });

    auto *sf = form();
    m_stabMode = new QComboBox;
    // same choices as Insta360 Studio (item data = index in kStabChoices)
    m_stabMode->addItem("FlowState", 0);
    addChoice(m_stabMode, QT_TRANSLATE_NOOP("Language", "FlowState + direction lock"), 1);
    addChoice(m_stabMode, QT_TRANSLATE_NOOP("Language", "FlowState + tilt recovery"), 2);
    addChoice(m_stabMode, QT_TRANSLATE_NOOP("Language", "FlowState + vibration reduction"), 3);
    addChoice(m_stabMode, QT_TRANSLATE_NOOP("Language", "Off"), 4);
    sf->addRow("Mode", m_stabMode);
    m_smooth = new QDoubleSpinBox;
    m_smooth->setRange(0.1, 30);
    m_smooth->setDecimals(2);
    m_smooth->setSuffix(" s");
    addField(sf, QT_TRANSLATE_NOOP("Language", "Heading smoothing"), sliderRow(m_smooth));
    m_yaw = mkAngle(-180, 180);
    m_pitch = mkAngle(-180, 180);
    m_roll = mkAngle(-180, 180);
    addField(sf, QT_TRANSLATE_NOOP("Language", "Yaw"), sliderRow(m_yaw));
    addField(sf, QT_TRANSLATE_NOOP("Language", "Pitch offset"), sliderRow(m_pitch));
    addField(sf, QT_TRANSLATE_NOOP("Language", "Roll"), sliderRow(m_roll));
    section(QT_TRANSLATE_NOOP("Language", "Stabilization (gyroscope)"), sf);

    auto *stf = form();
    m_blend = new QDoubleSpinBox;
    m_blend->setRange(0.5, 15);
    m_blend->setSuffix(" °");
    addField(stf, QT_TRANSLATE_NOOP("Language", "Blend width"), sliderRow(m_blend));
    m_readout = new QDoubleSpinBox;
    m_readout->setRange(-1, 60);
    m_readout->setDecimals(1);
    m_readout->setSuffix(" ms");
    m_readout->setSpecialValueText("auto");
    stf->addRow("Rolling shutter", m_readout);
    m_aiFlow = new QCheckBox;
    stf->addRow(m_aiFlow);
    m_closeSubjects = new QCheckBox;
    stf->addRow(m_closeSubjects);
    m_fusion = new QCheckBox;
    stf->addRow(m_fusion);
    m_exposure = new QCheckBox;
    stf->addRow(m_exposure);
    m_hw = new QCheckBox;
    m_hw->setChecked(true);
    stf->addRow(m_hw);
    auto *resetBtn = new QPushButton;
    stf->addRow(resetBtn);
    section(QT_TRANSLATE_NOOP("Language", "Stitching"), stf);

    left->addStretch();

    m_exportDialog = new QDialog(this);
    m_exportDialog->setWindowModality(Qt::WindowModal);
    auto *dialogLayout = new QVBoxLayout(m_exportDialog);
    auto *ef = form();
    dialogLayout->addLayout(ef);
    m_resolution = new QComboBox;
    addChoice(m_resolution, QT_TRANSLATE_NOOP("Language", "Match source resolution"), 0);
    m_resolution->addItem("7680 x 3840 (8K)", 7680);
    m_resolution->addItem("5760 x 2880 (6K)", 5760);
    m_resolution->addItem("3840 x 1920 (4K)", 3840);
    m_resolution->addItem("1920 x 960", 1920);
    addField(ef, QT_TRANSLATE_NOOP("Language", "Resolution"), m_resolution);
    m_codec = new QComboBox;
    for (OutCodec c : {OutCodec::ProResProxy, OutCodec::ProResLT, OutCodec::ProRes422, OutCodec::ProResHQ, OutCodec::HEVC,
                       OutCodec::H264})
        m_codec->addItem(codecName(c), int(c));
    m_codec->setCurrentIndex(1);
    ef->addRow("Format", m_codec);
    m_fps = new QComboBox;
    addChoice(m_fps, QT_TRANSLATE_NOOP("Language", "Match source frame rate"), 0.0);
    for (double f : {23.976, 24.0, 25.0, 29.97, 30.0, 50.0, 59.94, 60.0}) {
        const int index = m_fps->count();
        m_fps->addItem(QString(), f);
        language.onChange(m_fps, [this, index, f] {
            m_fps->setItemText(index, Language::tr("%1 fps (constant)").arg(f));
        });
    }
    addField(ef, QT_TRANSLATE_NOOP("Language", "Frame rate"), m_fps);
    m_bitrate = new QSpinBox;
    m_bitrate->setRange(10, 800);
    m_bitrate->setValue(189);
    m_bitrate->setSuffix(" Mb/s");
    addField(ef, QT_TRANSLATE_NOOP("Language", "Bitrate"), m_bitrate);
    m_bitDepth = new QComboBox;
    m_bitDepth->addItem("8 bits", 8);
    m_bitDepth->addItem("10 bits", 10);
    addField(ef, QT_TRANSLATE_NOOP("Language", "Bit depth"), m_bitDepth);
    m_audio = new QComboBox;
    addChoice(m_audio, QT_TRANSLATE_NOOP("Language", "Original track (copy)"), int(AudioMode::Copy));
    addChoice(m_audio, QT_TRANSLATE_NOOP("Language", "AAC 128 kb/s (as in Studio)"), int(AudioMode::Aac128));
    addChoice(m_audio, QT_TRANSLATE_NOOP("Language", "No audio"), int(AudioMode::None));
    ef->addRow("Audio", m_audio);
    m_proresKs = new QCheckBox;
    ef->addRow(m_proresKs);
    m_assemble = new QCheckBox;
    ef->addRow(m_assemble);
    auto *outRow = new QHBoxLayout;
    m_outDir = new QLineEdit;
    auto *outBtn = new QPushButton("…");
    outBtn->setFixedWidth(34);
    outRow->addWidget(m_outDir);
    outRow->addWidget(outBtn);
    addField(ef, QT_TRANSLATE_NOOP("Language", "Folder"), outRow);
    auto *dialogButtons = new QDialogButtonBox;
    m_startExportBtn = dialogButtons->addButton(QString(), QDialogButtonBox::AcceptRole);
    m_startExportBtn->setDefault(true);
    auto *dismissExport = dialogButtons->addButton(QDialogButtonBox::Cancel);
    dialogLayout->addWidget(dialogButtons);
    connect(dialogButtons, &QDialogButtonBox::accepted, m_exportDialog, &QDialog::accept);
    connect(dialogButtons, &QDialogButtonBox::rejected, m_exportDialog, &QDialog::reject);

    // the sections scroll when the window is lower than all of them
    auto *options = new QWidget;
    options->setObjectName("panel");
    options->setAttribute(Qt::WA_StyledBackground);
    options->setLayout(left);
    auto *scroll = new QScrollArea;
    scroll->setWidget(options);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    il->addWidget(scroll, 1);
    middle->addWidget(inspector);

    // ---- timeline: tool strip, then the track
    auto *strip = panel("bar");
    auto *trow = new QHBoxLayout(strip);
    trow->setContentsMargins(12, 4, 10, 4);
    m_timelineLabel = new QLabel;
    m_timelineLabel->setObjectName("heading");
    auto *clipLeft = tool("left", QT_TRANSLATE_NOOP("Language", "Move the selected clip earlier in the timeline"));
    auto *clipRight = tool("right", QT_TRANSLATE_NOOP("Language", "Move the selected clip later in the timeline"));
    auto *clipRemove = new QPushButton;
    auto *clipClear = new QPushButton;
    trow->addWidget(m_timelineLabel, 1);
    trow->addWidget(clipLeft);
    trow->addWidget(clipRight);
    trow->addSpacing(8);
    trow->addWidget(clipRemove);
    trow->addWidget(clipClear);
    m_timelineView = new TimelineWidget;
    auto *timelineBlock = new QWidget;
    auto *tb = new QVBoxLayout(timelineBlock);
    tb->setContentsMargins(0, 0, 0, 0);
    tb->setSpacing(1);
    tb->addWidget(strip);
    tb->addWidget(m_timelineView, 1);
    m_vSplit->addWidget(timelineBlock);

    // ---- bottom: progress and journal
    auto *bottom = panel("well");
    auto *bl = new QVBoxLayout(bottom);
    bl->setContentsMargins(0, 0, 0, 0);
    bl->setSpacing(0);
    m_progress = new QProgressBar;
    m_progress->setFixedHeight(18);
    bl->addWidget(m_progress);
    m_log = new QPlainTextEdit;
    m_log->setReadOnly(true);
    m_log->setMinimumHeight(36);
    bl->addWidget(m_log, 1);
    m_vSplit->addWidget(bottom);
    m_hSplit->setStretchFactor(1, 1); // a larger window gives its room to the monitor
    m_vSplit->setStretchFactor(0, 1);
    m_hSplit->setSizes({250, 870, 380});
    m_vSplit->setSizes({640, 140, 92});
    setCentralWidget(central);

    connect(addBtn, &QPushButton::clicked, this, [this] {
        QSettings st;
        const QStringList f = QFileDialog::getOpenFileNames(this, Language::tr("Insta360 files"), st.value("lastDir").toString(),
                                                            Language::tr("Insta360 videos (*.insv);;All files (*)"));
        if (!f.isEmpty()) st.setValue("lastDir", QFileInfo(f.first()).absolutePath());
        addFiles(f);
    });
    connect(rmBtn, &QPushButton::clicked, this, [this] { qDeleteAll(m_files->selectedItems()); });
    connect(outBtn, &QPushButton::clicked, this, [this] {
        QString d = QFileDialog::getExistingDirectory(m_exportDialog, Language::tr("Output folder"), m_outDir->text());
        if (!d.isEmpty()) m_outDir->setText(d);
    });
    connect(resetBtn, &QPushButton::clicked, this, &MainWindow::restoreDefaults);
    connect(m_playBtn, &QPushButton::clicked, this, &MainWindow::togglePlay);
    m_sound = new AudioPreview(this);
    connect(m_sound, &AudioPreview::failed, this, [this](const QString &message) { appendLog(Language::tr("Preview audio: ") + message); });
    connect(m_soundBtn, &QPushButton::toggled, this, &MainWindow::setSound);
    setPlaying(false);
    connect(m_time, &QSlider::sliderReleased, this, &MainWindow::updatePreview);
    // while the handle is dragged: quick preview on key frames; keyboard or click on the bar: exact frame
    connect(m_time, &QSlider::valueChanged, this, [this] {
        setPlaying(false); // moving the slider stops the playback (the request below stops the player)
        requestPreview(m_time->isSliderDown());
    });
    connect(m_files, &QListWidget::currentRowChanged, this, &MainWindow::fileChanged);
    connect(m_time, &QSlider::valueChanged, this, [this] {
        m_timeLabel->setText(timeText(currentTime()) + " / " + timeText(m_duration));
    });
    connect(inBtn, &QPushButton::clicked, this, &MainWindow::markIn);
    connect(outBtn2, &QPushButton::clicked, this, &MainWindow::markOut);
    connect(clearMarks, &QPushButton::clicked, this, [this] { m_in = m_out = -1; refreshMarks(); });
    connect(addClip, &QPushButton::clicked, this, &MainWindow::addToTimeline);
    // I / O / space as in an editing program (not while typing in a field)
    auto key = [this](const QKeySequence &keys, auto slot) {
        auto *shortcut = new QShortcut(keys, this);
        connect(shortcut, &QShortcut::activated, this, slot);
    };
    key(Qt::Key_I, &MainWindow::markIn);
    key(Qt::Key_O, &MainWindow::markOut);
    key(Qt::Key_Space, &MainWindow::togglePlay);
    key(Qt::Key_Left, [this] { m_time->setValue(m_time->value() - 1); });
    key(Qt::Key_Right, [this] { m_time->setValue(m_time->value() + 1); });
    auto moveClip = [this](int by) {
        const int i = m_timelineView->selected(), j = i + by;
        if (i < 0 || j < 0 || j >= m_timeline.size()) return;
        m_timeline.swapItemsAt(i, j);
        refreshTimeline(j);
    };
    connect(clipLeft, &QPushButton::clicked, this, [moveClip] { moveClip(-1); });
    connect(clipRight, &QPushButton::clicked, this, [moveClip] { moveClip(1); });
    connect(clipRemove, &QPushButton::clicked, this, [this] {
        const int i = m_timelineView->selected();
        if (i < 0 || i >= m_timeline.size()) return;
        m_timeline.removeAt(i);
        refreshTimeline();
    });
    connect(clipClear, &QPushButton::clicked, this, [this] { m_timeline.clear(); refreshTimeline(); });
    m_timelineView->onActivated = [this](int index) { openClip(index); };
    refreshTimeline();
    fileChanged();
    connect(m_exportBtn, &QPushButton::clicked, this, &MainWindow::openExportSettings);
    connect(m_cancelBtn, &QPushButton::clicked, this, [this] {
        m_queue.clear();
        m_cancelled = true;
        for (Running *run : m_running) run->exporter->cancel();
    });
    auto syncCodec = [this] {
        const bool prores = isProRes(OutCodec(m_codec->currentData().toInt()));
        m_bitrate->setEnabled(!prores);
        m_bitDepth->setEnabled(!prores);
        m_proresKs->setEnabled(prores);
    };
    connect(m_codec, &QComboBox::currentIndexChanged, this, syncCodec);
    syncCodec();
    // any setting that changes the picture refreshes the monitor, once the typing or clicking pauses
    m_settingsTimer = new QTimer(this);
    m_settingsTimer->setSingleShot(true);
    m_settingsTimer->setInterval(150);
    connect(m_settingsTimer, &QTimer::timeout, this, &MainWindow::settingsChanged);
    auto later = [this] { m_settingsTimer->start(); };
    connect(m_stabMode, &QComboBox::currentIndexChanged, this, later);
    for (QDoubleSpinBox *box : {m_smooth, m_yaw, m_pitch, m_roll, m_blend, m_readout})
        connect(box, &QDoubleSpinBox::valueChanged, this, later);
    for (QCheckBox *box : {m_aiFlow, m_closeSubjects, m_fusion, m_exposure, m_hw})
        connect(box, &QCheckBox::toggled, this, later);
    auto syncStab = [this] { m_smooth->setEnabled(m_stabMode->currentData().toInt() == 1); };
    connect(m_stabMode, &QComboBox::currentIndexChanged, this, syncStab);
    syncStab();

    // Stabilisation and stitching start from the conditions of the reference test export; what
    // the user last chose (saved below, under versioned keys) then takes over.
    restoreDefaults();
    QSettings st;
    m_outDir->setText(st.value("outDir").toString());
    m_codec->setCurrentIndex(st.value("codec", 1).toInt());
    m_resolution->setCurrentIndex(st.value("resolution", 0).toInt());
    m_bitrate->setValue(st.value("bitrate", 189).toInt());
    m_fps->setCurrentIndex(st.value("fps", 0).toInt());
    m_bitDepth->setCurrentIndex(st.value("bitDepth", 0).toInt());
    m_audio->setCurrentIndex(st.value("audio", 0).toInt());
    m_assemble->setChecked(st.value("assemble", false).toBool());
    m_soundBtn->setChecked(st.value("sonApercu", true).toBool());
    setSound(m_soundBtn->isChecked());
    m_hSplit->restoreState(st.value("panneauxH1").toByteArray());
    m_vSplit->restoreState(st.value("panneauxV1").toByteArray());
    restoreGeometry(st.value("fenetre1").toByteArray());
    st.beginGroup(kProcessingGroup);
    m_stabMode->setCurrentIndex(st.value("stabChoice", m_stabMode->currentIndex()).toInt());
    m_smooth->setValue(st.value("smoothWindow", m_smooth->value()).toDouble());
    m_aiFlow->setChecked(st.value("aiFlow", m_aiFlow->isChecked()).toBool());
    m_fusion->setChecked(st.value("imageFusion", m_fusion->isChecked()).toBool());
    m_closeSubjects->setChecked(st.value("flowRefine", m_closeSubjects->isChecked()).toBool());
    m_exposure->setChecked(st.value("matchExposure", m_exposure->isChecked()).toBool());

    language.onChange(this, [=, this, &language] {
        setLocale(QLocale(language.isFrench() ? QLocale::French : QLocale::English));
        languageLabel->setText(Language::tr("Language"));
        setWindowTitle(Language::tr("insv360 – Insta360 360° stitching"));
        brandSub->setText(Language::tr("Insta360 360° stitching"));
        m_cancelBtn->setText(Language::tr("Cancel"));
        m_exportBtn->setText(Language::tr("Export"));
        m_exportDialog->setWindowTitle(Language::tr("Export settings"));
        m_exportDialog->setLocale(locale());
        m_startExportBtn->setText(Language::tr("Start export"));
        dismissExport->setText(Language::tr("Cancel"));
        addBtn->setText(Language::tr("Add…"));
        rmBtn->setText(Language::tr("Remove"));
        m_reframeBox->setText(Language::tr("Reframed view"));
        addClip->setText(Language::tr("Add to timeline  ↓"));
        resetView->setText(Language::tr("Reset view"));
        m_aiFlow->setText(Language::tr("Dynamic stitching (AI optical flow)"));
        m_closeSubjects->setText(Language::tr("Close subjects (refined AI flow)"));
        m_fusion->setText(Language::tr("Image fusion"));
        m_exposure->setText(Language::tr("Match lens exposure"));
        m_hw->setText(Language::tr("Hardware decoding (NVDEC)"));
        resetBtn->setText(Language::tr("Restore reference settings"));
        m_proresKs->setText(Language::tr("ProRes: use prores_ks encoder (slower)"));
        m_assemble->setText(Language::tr("Join timeline into one video"));
        clipRemove->setText(Language::tr("Remove clip"));
        clipClear->setText(Language::tr("Clear"));
        m_exportBtn->setToolTip(Language::tr("Open export settings for timeline clips or full videos"));
        m_files->setToolTip(Language::tr(".insv files (you can also drag them into the window)"));
        m_reframeBox->setToolTip(Language::tr("Drag, click or scroll to explore the scene. Clear this box to see the full panorama.\n"
                "The export always includes the full 360° video."));
        m_fpsLabel->setToolTip(Language::tr("Frames displayed per second during playback."));
        m_preview->setText(Language::tr("Add an .insv file"));
        addClip->setToolTip(Language::tr("Append the selection to the timeline.\n"
                "With no marks, the whole video is added."));
        resetView->setToolTip(Language::tr("Restore the initial direction and field of view"));
        m_stabMode->setToolTip(Language::tr("FlowState: level horizon and fixed heading.\n"
                "Direction lock: follows the camera with a smoothed heading.\n"
                "Tilt recovery and vibration reduction smooth the camera orientation and retain its tilt."));
        m_smooth->setToolTip(Language::tr("Heading smoothing window in direction lock mode (Studio: 3 s)"));
        m_readout->setToolTip(Language::tr("Sensor readout time for rolling shutter correction (0 = off)"));
        m_aiFlow->setToolTip(Language::tr("Align the two lens views along the seam using Studio's AIFLOW network."));
        m_closeSubjects->setToolTip(Language::tr("Run two extra AI flow passes for subjects very close to the camera at the seam. The default is one pass."));
        m_fusion->setToolTip(Language::tr("Reduce color differences between the lens views along the seam."));
        resetBtn->setToolTip(Language::tr("Restore the reference stabilization and stitching settings:\n"
                "direction lock, 3 s smoothing, zero offsets, 6° blend, automatic rolling shutter,\n"
                "AI flow and image fusion on, extra flow passes and exposure matching off.\n"
                "Resolution, format and output folder are kept."));
        m_fps->setToolTip(Language::tr("At a constant frame rate, each output frame uses the nearest source frame."));
        m_audio->setToolTip(Language::tr("Studio also applies AI wind noise reduction when encoding AAC at 128 kb/s. This option encodes AAC only."));
        m_assemble->setToolTip(Language::tr("Join clips into a single video without re-encoding.\n"
                "When unchecked, each clip gets its own file (_01, _02…).\n"
                "Joining temporarily needs twice the disk space of the final video."));
        m_outDir->setPlaceholderText(Language::tr("Next to the source file"));
        m_preview->setToolTip(Language::tr("Reframed view: drag to look around, click to center on a point,\n"
                "scroll to zoom and double-click to reset the view."));
        m_timelineView->setToolTip(Language::tr("Clips in export order. Click to select a clip or double-click to review it in the monitor."));
        updateSoundToolTip(m_soundBtn->isChecked());
        m_preview->onViewChanged();
        refreshTimeline();
        refreshMarks();
        if (m_queueTotal > 0) updateProgress();
    });
}

// Stabilisation and stitching widgets <- ExportSettings' defaults, which are the conditions of
// the reference test export (codes_candidats.md): --stab direction, everything else untouched.
void MainWindow::restoreDefaults()
{
    const ExportSettings def;
    int stab = 4;
    switch (def.stab.mode) {
    case StabMode::Lock: stab = 0; break;
    case StabMode::Follow: stab = 1; break;
    case StabMode::Tilt: stab = 2; break;
    case StabMode::Vibration: stab = 3; break;
    case StabMode::Off: stab = 4; break;
    }
    m_stabMode->setCurrentIndex(m_stabMode->findData(stab));
    m_smooth->setValue(def.stab.followSmoothSec);
    m_yaw->setValue(def.stab.yawOffsetDeg);
    m_pitch->setValue(def.stab.pitchOffsetDeg);
    m_roll->setValue(def.stab.rollOffsetDeg);
    m_blend->setValue(def.stitch.blendDeg);
    m_readout->setValue(def.stitch.readoutMs < 0 ? -1 : def.stitch.readoutMs);
    m_aiFlow->setChecked(def.stitch.aiFlow);
    m_closeSubjects->setChecked(def.stitch.flowRefine > 0);
    m_fusion->setChecked(def.stitch.imageFusion);
    m_exposure->setChecked(def.stitch.matchExposure);
}

MainWindow::~MainWindow()
{
    {
        std::lock_guard lock(m_previewMutex);
        m_previewQuit = true;
    }
    m_previewWake.notify_all();
    m_previewThread.join();
    QSettings st;
    st.setValue("outDir", m_outDir->text());
    st.setValue("codec", m_codec->currentIndex());
    st.setValue("resolution", m_resolution->currentIndex());
    st.setValue("bitrate", m_bitrate->value());
    st.setValue("fps", m_fps->currentIndex());
    st.setValue("bitDepth", m_bitDepth->currentIndex());
    st.setValue("audio", m_audio->currentIndex());
    st.setValue("assemble", m_assemble->isChecked());
    st.setValue("sonApercu", m_soundBtn->isChecked());
    st.beginGroup(kProcessingGroup);
    st.setValue("stabChoice", m_stabMode->currentIndex());
    st.setValue("smoothWindow", m_smooth->value());
    st.setValue("aiFlow", m_aiFlow->isChecked());
    st.setValue("imageFusion", m_fusion->isChecked());
    st.setValue("flowRefine", m_closeSubjects->isChecked());
    st.setValue("matchExposure", m_exposure->isChecked());
}

void MainWindow::selfTest(const QString &file, const QString &outDir)
{
    addFiles({file});
    m_outDir->setText(outDir);
    fprintf(stderr, "durée : %.1f s, taille minimale de la fenêtre : %d x %d\n", m_duration, minimumSizeHint().width(), minimumSizeHint().height());
    m_time->setValue(qEnvironmentVariable("INSV360_GUI_TEST_FROM", "100").toInt()); // 10.0 s
    // a stabilisation setting must change the picture of the monitor, paused then playing
    QTimer::singleShot(2500, this, [this] {
        const QImage before = m_preview->grab().toImage();
        m_yaw->setValue(90);
        QTimer::singleShot(2500, this, [this, before] {
            const QImage turned = m_preview->grab().toImage();
            fprintf(stderr, "lacet 90° à l'arrêt : image du moniteur %s\n", turned == before ? "INCHANGÉE" : "changée");
            if (const QString shot = qEnvironmentVariable("INSV360_GUI_TEST_SHOT"); !shot.isEmpty()) turned.save(shot + ".lacet90.png");
            m_yaw->setValue(0);
            m_stabMode->setCurrentIndex(4); // off, while playing
        });
    });
    QTimer::singleShot(7000, this, [this] { togglePlay(); }); // 4 s of playback, then pause
    QTimer::singleShot(9000, this, [this] {
        m_stabMode->setCurrentIndex(1);
        fprintf(stderr, "réglage changé en lecture : %s, curseur à %.1f s\n", m_playing ? "en lecture" : "à l'arrêt", currentTime());
    });
    QTimer::singleShot(11000, this, [this] {
        fprintf(stderr, "lecture : %s, %s, curseur à %.1f s\n", m_playing ? "en lecture" : "à l'arrêt",
                qPrintable(m_fpsLabel->text()), currentTime());
        togglePlay();
        fprintf(stderr, "pause : %s, curseur à %.1f s\n", m_playing ? "en lecture" : "à l'arrêt", currentTime());
        if (const QString shot = qEnvironmentVariable("INSV360_GUI_TEST_SHOT"); !shot.isEmpty()) {
            QElapsedTimer clock;
            clock.start();
            m_preview->grab().save(shot + ".vue0.png");
            grab().save(shot + ".fenetre.png"); // the whole window
            m_preview->setView(-90, -20, 70);
            clock.restart();
            const QPixmap turned = m_preview->grab(); // new direction: the reading map is rebuilt
            const qint64 withMap = clock.restart();
            m_preview->grab();                        // same direction, as for the next frame of a playback
            fprintf(stderr, "vue recadrée %d x %d : %lld ms après un changement de vue, %lld ms par image ensuite\n",
                    m_preview->width(), m_preview->height(), withMap, clock.elapsed());
            turned.save(shot + ".vue1.png");
            m_preview->resetView();
        }
        m_time->setValue(10); // 1.0 s
        markIn();
        m_time->setValue(30);
        markOut();
        addToTimeline();
        m_time->setValue(50);
        markIn();
        m_time->setValue(60);
        markOut();
        addToTimeline();
        m_time->setValue(80);
        markIn();
        m_assemble->setChecked(qEnvironmentVariableIntValue("INSV360_GUI_TEST_JOIN") == 1);
        m_exportBtn->click();
        m_startExportBtn->click();
        auto *timer = new QTimer(this);
        connect(timer, &QTimer::timeout, this, [this] {
            if (!m_running.isEmpty() || !m_queue.isEmpty() || m_joinThread) return;
            if (const QString shot = qEnvironmentVariable("INSV360_GUI_TEST_SHOT"); !shot.isEmpty()) grab().save(shot);
            std::quick_exit(0); // without saving the settings
        });
        timer->start(200);
    });
}

void MainWindow::addFiles(const QStringList &files)
{
    for (const QString &f : files) {
        if (!m_files->findItems(f, Qt::MatchExactly).isEmpty()) continue;
        m_files->addItem(f);
    }
    if (m_files->currentRow() < 0 && m_files->count()) m_files->setCurrentRow(0);
}

void MainWindow::dragEnterEvent(QDragEnterEvent *e)
{
    if (e->mimeData()->hasUrls()) e->acceptProposedAction();
}

void MainWindow::dropEvent(QDropEvent *e)
{
    QStringList f;
    for (const QUrl &u : e->mimeData()->urls())
        if (u.isLocalFile() && u.toLocalFile().endsWith(".insv", Qt::CaseInsensitive)) f << u.toLocalFile();
    addFiles(f);
}

void MainWindow::closeEvent(QCloseEvent *e)
{
    if (!m_running.isEmpty()) {
        if (QMessageBox::question(this, Language::tr("Export in progress"), Language::tr("Cancel the current export and quit?")) != QMessageBox::Yes) {
            e->ignore();
            return;
        }
        m_queue.clear();
        for (Running *run : m_running) run->exporter->cancel();
        for (Running *run : m_running) run->thread->wait();
    }
    if (m_joinThread) m_joinThread->wait(); // short: a copy
    QSettings st;
    st.setValue("panneauxH1", m_hSplit->saveState());
    st.setValue("panneauxV1", m_vSplit->saveState());
    st.setValue("fenetre1", saveGeometry());
    e->accept();
}

ExportSettings MainWindow::settingsFor(const QString &input) const
{
    ExportSettings s;
    s.input = input;
    s.codec = OutCodec(m_codec->currentData().toInt());
    s.width = m_resolution->currentData().toInt();
    s.hevcBitrateMbps = m_bitrate->value();
    s.bitDepth = m_bitDepth->currentData().toInt();
    s.fps = m_fps->currentData().toDouble();
    s.audio = AudioMode(m_audio->currentData().toInt());
    s.hwDecode = m_hw->isChecked();
    s.proresKs = m_proresKs->isChecked();
    switch (m_stabMode->currentData().toInt()) {
    case 0: s.stab.mode = StabMode::Lock; break;
    case 1: s.stab.mode = StabMode::Follow; break;
    case 2: s.stab.mode = StabMode::Tilt; break;
    case 3: s.stab.mode = StabMode::Vibration; break;
    default: s.stab.mode = StabMode::Off; break;
    }
    s.stab.followSmoothSec = m_smooth->value();
    s.stab.yawOffsetDeg = m_yaw->value();
    s.stab.pitchOffsetDeg = m_pitch->value();
    s.stab.rollOffsetDeg = m_roll->value();
    s.stitch.blendDeg = m_blend->value();
    s.stitch.matchExposure = m_exposure->isChecked();
    s.stitch.aiFlow = m_aiFlow->isChecked();
    s.stitch.imageFusion = m_fusion->isChecked();
    s.stitch.adaptiveSeam = true;
    s.stitch.flowRefine = m_closeSubjects->isChecked() ? 2 : 0;
    s.stitch.readoutMs = m_readout->value() < 0 ? -1 : m_readout->value();
    QFileInfo fi(input);
    const QString dir = m_outDir->text().isEmpty() ? fi.absolutePath() : m_outDir->text();
    s.output = QDir(dir).filePath(fi.completeBaseName() + "_360." + codecExtension(s.codec));
    return s;
}

void MainWindow::updatePreview() { requestPreview(false); }

void MainWindow::requestPreview(bool fast)
{
    auto *it = m_files->currentItem();
    if (!it) return;
    {
        std::lock_guard lock(m_previewMutex);
        m_previewPending = PreviewRequest{settingsFor(it->text()), currentTime(), fast, ++m_previewSerial, false};
    }
    m_previewWake.notify_all();
}

void MainWindow::showFrame(const PreviewFrame &frame, bool fast) { m_preview->setFrame(frame, fast); }

void MainWindow::setPlaying(bool playing)
{
    m_playing = playing;
    m_playBtn->setIcon(ui::glyph(playing ? "pause" : "play", playing ? ui::kAccent : QColor(206, 206, 210)));
    if (!playing) {
        m_fpsLabel->clear();
        m_sound->stop();
    }
}

// The loudspeaker button: sound of the monitor on, or off (crossed out)
void MainWindow::setSound(bool on)
{
    m_soundBtn->setIcon(ui::glyph(on ? "speaker" : "speaker-off", on ? QColor(206, 206, 210) : QColor(128, 128, 134)));
    updateSoundToolTip(on);
    m_sound->setMuted(!on);
    if (on && m_playing) startPlay(currentTime()); // joins the playback in progress
}

void MainWindow::updateSoundToolTip(bool on)
{
    m_soundBtn->setToolTip(on ? Language::tr("Preview audio is on (click to mute)")
                              : Language::tr("Preview audio is muted (click to enable)"));
}

// Plays from the slider position with the current settings; pause shows the exact frame reached.
void MainWindow::togglePlay()
{
    auto *it = m_files->currentItem();
    if (!it) return;
    if (m_playing) {
        setPlaying(false);
        requestPreview(false);
        return;
    }
    startPlay(m_duration > 1 && currentTime() >= m_duration - 0.2 ? 0 : currentTime()); // at the end: from the start
}

void MainWindow::startPlay(double from)
{
    auto *it = m_files->currentItem();
    if (!it) return;
    {
        std::lock_guard lock(m_previewMutex);
        m_previewPending = PreviewRequest{settingsFor(it->text()), from, false, ++m_previewSerial, true};
    }
    m_previewWake.notify_all();
    setPlaying(true);
}

// The monitor shows the current settings: a new frame when paused, the playback goes on with them
// when playing.
void MainWindow::settingsChanged()
{
    if (m_playing) startPlay(currentTime());
    else updatePreview();
}

double MainWindow::currentTime() const { return m_time->value() / 10.0; }

// Another file is selected: the slider covers its duration in tenths of a second, the marks are
// cleared.
void MainWindow::fileChanged()
{
    m_duration = 0;
    m_in = m_out = -1;
    if (auto *it = m_files->currentItem()) {
        m_duration = Exporter::duration(it->text());
        if (m_duration <= 0) appendLog(Language::tr("Could not read duration: ") + it->text());
    }
    m_clipTitle->setText(m_files->currentItem() ? QFileInfo(m_files->currentItem()->text()).fileName() : QString());
    m_time->setEnabled(m_duration > 0);
    m_time->setRange(0, std::max(1, int(std::floor(m_duration * 10))));
    m_time->setPageStep(50); // 5 s
    m_time->setValue(0);
    m_timeLabel->setText(timeText(0) + " / " + timeText(m_duration));
    refreshMarks();
    updatePreview();
}

// The selection of the monitor, on the slider and in words
void MainWindow::refreshMarks()
{
    QList<QPair<int, int>> spans;
    if (m_in >= 0 && m_out > m_in) spans << qMakePair(int(std::lround(m_in * 10)), int(std::lround(m_out * 10)));
    m_time->setMarks(spans, m_in >= 0 && m_out < 0 ? int(std::lround(m_in * 10)) : -1);
    if (m_in >= 0 && m_out > m_in)
        m_selectionLabel->setText(QStringLiteral("%1 → %2   (%3 s)").arg(timeText(m_in), timeText(m_out)).arg(m_out - m_in, 0, 'f', 1));
    else if (m_in >= 0)
        m_selectionLabel->setText(Language::tr("In point at %1").arg(timeText(m_in)));
    else
        m_selectionLabel->setText(Language::tr("Whole video"));
}

void MainWindow::markIn()
{
    if (!m_files->currentItem()) return;
    m_in = currentTime();
    if (m_out <= m_in) m_out = -1; // an out mark before the new in mark no longer makes a selection
    refreshMarks();
}

void MainWindow::markOut()
{
    if (!m_files->currentItem()) return;
    const double in = std::max(0.0, m_in), out = currentTime();
    if (out <= in) {
        appendLog(Language::tr("The out point (%1) must be after the in point (%2).").arg(timeText(out), timeText(in)));
        return;
    }
    m_in = in;
    m_out = out;
    refreshMarks();
}

// The selection of the monitor (the whole file without marks) becomes the last clip of the timeline.
void MainWindow::addToTimeline()
{
    auto *it = m_files->currentItem();
    if (!it || m_duration <= 0) return;
    Clip clip{it->text(), std::max(0.0, m_in), m_out > m_in ? m_out : m_duration};
    if (clip.out <= clip.in) return;
    m_timeline << clip;
    m_in = m_out = -1;
    refreshMarks();
    refreshTimeline(int(m_timeline.size()) - 1);
}

void MainWindow::refreshTimeline(int select)
{
    QList<TimelineWidget::Item> items;
    double total = 0;
    for (const Clip &clip : m_timeline) {
        items << TimelineWidget::Item{QFileInfo(clip.file).completeBaseName(), clip.out - clip.in};
        total += clip.out - clip.in;
    }
    m_timelineView->setItems(items, select == -2 ? m_timelineView->selected() : select);
    m_timelineLabel->setText(m_timeline.isEmpty() ? QStringLiteral("Timeline")
                                                  : Language::tr("Timeline: %1 clip%2, %3").arg(m_timeline.size())
                                                        .arg(m_timeline.size() > 1 ? "s" : "").arg(timeText(total)));
}

void MainWindow::openClip(int index)
{
    if (index < 0 || index >= m_timeline.size()) return;
    const Clip clip = m_timeline[index];
    QList<QListWidgetItem *> found = m_files->findItems(clip.file, Qt::MatchExactly);
    if (found.isEmpty()) {
        addFiles({clip.file});
        found = m_files->findItems(clip.file, Qt::MatchExactly);
        if (found.isEmpty()) return;
    }
    if (m_files->currentItem() != found.first()) m_files->setCurrentItem(found.first()); // -> fileChanged()
    m_in = clip.in;
    m_out = clip.out;
    refreshMarks();
    m_time->setValue(int(std::lround(clip.in * 10)));
}

void MainWindow::openExportSettings()
{
    if (m_exportDialog->isVisible() || !m_running.isEmpty() || m_joinThread) return;
    m_assemble->setEnabled(m_timeline.size() > 1);
    m_startExportBtn->setEnabled(!m_timeline.isEmpty() || m_files->count() > 0);

    // Keep the last confirmed choices if the user dismisses the dialog.
    QList<std::pair<QComboBox *, int>> selections;
    for (auto *box : {m_codec, m_resolution, m_fps, m_bitDepth, m_audio})
        selections.emplaceBack(box, box->currentIndex());
    const int bitrate = m_bitrate->value();
    const QString folder = m_outDir->text();
    const bool proresKs = m_proresKs->isChecked(), assemble = m_assemble->isChecked();
    connect(m_exportDialog, &QDialog::finished, this, [=, this](int result) {
        if (result == QDialog::Accepted) {
            startExport();
            return;
        }
        for (const auto &[box, index] : selections) box->setCurrentIndex(index);
        m_bitrate->setValue(bitrate);
        m_outDir->setText(folder);
        m_proresKs->setChecked(proresKs);
        m_assemble->setChecked(assemble);
    }, Qt::SingleShotConnection);
    m_exportDialog->open();
}

// Exports the timeline (one job per clip). With an empty timeline: the selected files, whole.
void MainWindow::startExport()
{
    if (!m_running.isEmpty() || m_joinThread) return;
    m_queue.clear();
    m_parts.clear();
    m_assembled.clear();
    if (m_timeline.isEmpty()) {
        QList<QListWidgetItem *> sel = m_files->selectedItems();
        if (sel.isEmpty())
            for (int i = 0; i < m_files->count(); ++i) sel << m_files->item(i);
        for (auto *it : sel) m_queue << Job{settingsFor(it->text()), int(m_queue.size()) + 1};
    } else {
        const bool join = m_assemble->isChecked() && m_timeline.size() > 1;
        for (int i = 0; i < m_timeline.size(); ++i) {
            const Clip &clip = m_timeline[i];
            ExportSettings s = settingsFor(clip.file);
            s.startSec = clip.in;
            s.endSec = clip.out;
            const QFileInfo out(s.output);
            if (join) {
                if (m_assembled.isEmpty()) { // in the folder of the first clip, never over an existing file
                    for (int n = 1; m_assembled.isEmpty() || QFileInfo::exists(m_assembled); ++n)
                        m_assembled = out.dir().filePath(QStringLiteral("%1_montage%2.%3").arg(out.completeBaseName())
                                                             .arg(n > 1 ? QStringLiteral("_%1").arg(n) : QString(), out.suffix()));
                }
                s.output = QFileInfo(m_assembled).dir().filePath(QStringLiteral(".%1_partie%2.%3")
                               .arg(QFileInfo(m_assembled).completeBaseName()).arg(i + 1, 2, 10, QChar('0')).arg(out.suffix()));
                m_parts << s.output;
            } else { // one file per clip, numbered in timeline order
                s.output = out.dir().filePath(QStringLiteral("%1_%2.%3").arg(out.completeBaseName())
                                                  .arg(i + 1, 2, 10, QChar('0')).arg(out.suffix()));
            }
            m_queue << Job{s, i + 1};
        }
    }
    if (m_queue.isEmpty()) return;
    m_queueTotal = int(m_queue.size());
    // Exports at a time: two as soon as there are two clips. Measured on 4K ProRes LT clips
    // (TODO.md): 60 images/s one at a time, 97 with two, 73 with three.
    m_parallelNow = std::min(2, m_queueTotal);
    m_finished = 0;
    m_failed = 0;
    m_cancelled = false;
    if (m_queueTotal > 1) appendLog(Language::tr("%1 clips, %2 at a time").arg(m_queueTotal).arg(m_parallelNow));
    setBusy(true);
    startJobs();
}

void MainWindow::updateProgress()
{
    double parts = m_finished, fps = 0;
    for (const Running *run : m_running) {
        if (run->total > 0) parts += std::min(1.0, double(run->done) / run->total);
        fps += run->fps;
    }
    m_progress->setMaximum(std::max(1, m_queueTotal) * 1000);
    m_progress->setValue(int(parts * 1000));
    m_progress->setFormat(m_joinThread ? Language::tr("Joining clips…")
        : m_queueTotal > 1
        ? Language::tr("%p%  –  %1 / %2 finished  –  %3 fps").arg(m_finished).arg(m_queueTotal).arg(fps, 0, 'f', 1)
        : m_running.isEmpty() ? QStringLiteral("%p%")
        : Language::tr("%p%  –  %1 / %2  –  %3 fps").arg(m_running.first()->done).arg(m_running.first()->total).arg(fps, 0, 'f', 1));
}

void MainWindow::startJobs()
{
    while (!m_queue.isEmpty() && m_running.size() < m_parallelNow) {
        const Job job = m_queue.takeFirst();
        const ExportSettings s = job.settings;
        const int number = job.number;
        appendLog(QStringLiteral("→ %1 (%2/%3)").arg(s.output).arg(number).arg(m_queueTotal));

        auto *run = new Running;
        for (QOffscreenSurface *surface : m_exportSurfaces) { // a surface no running export uses
            const bool busy = std::any_of(m_running.begin(), m_running.end(), [&](const Running *r) { return r->surface == surface; });
            if (!busy) { run->surface = surface; break; }
        }
        auto *ex = new Exporter(run->surface);
        run->exporter = ex;
        m_running << run;
        const QString tag = m_queueTotal > 1 ? QStringLiteral("[%1] ").arg(number) : QString();
        connect(ex, &Exporter::progress, this, [this, run](int f, int total, double fps) {
            run->done = f;
            run->total = total;
            run->fps = fps;
            updateProgress();
        }, Qt::QueuedConnection);
        connect(ex, &Exporter::log, this, [this, tag](const QString &msg) { appendLog(tag + msg); }, Qt::QueuedConnection);

        const bool part = !m_parts.isEmpty();
        run->thread = QThread::create([this, ex, s, tag, part] {
            QString err;
            bool ok = ex->run(s, &err);
            QMetaObject::invokeMethod(this, [this, ok, err, tag, part, out = s.output] {
                if (!ok) ++m_failed;
                if (!ok) appendLog(tag + "✘ " + err);
                else if (!part) appendLog(tag + "✔ " + out);
            }, Qt::QueuedConnection);
        });
        ex->moveToThread(run->thread);
        connect(run->thread, &QThread::finished, this, [this, run] {
            run->thread->deleteLater();
            run->exporter->deleteLater();
            m_running.removeOne(run);
            delete run;
            ++m_finished;
            startJobs();
            updateProgress();
        });
        run->thread->start();
    }
    if (m_queue.isEmpty() && m_running.isEmpty()) finishExport();
}

// Every export has ended: joins the clips in one file if asked, then the window is free again.
void MainWindow::finishExport()
{
    if (m_parts.isEmpty()) { setBusy(false); return; }
    const QStringList parts = m_parts;
    const QString output = m_assembled;
    m_parts.clear();
    if (m_failed || m_cancelled) {
        for (const QString &part : parts) QFile::remove(part);
        appendLog(Language::tr("Joining cancelled because a clip was not exported."));
        setBusy(false);
        return;
    }
    appendLog(Language::tr("Joining %1 clips…").arg(parts.size()));
    m_joinThread = QThread::create([this, parts, output] {
        QString err;
        const bool ok = Exporter::concat(parts, output, &err);
        for (const QString &part : parts) QFile::remove(part);
        QMetaObject::invokeMethod(this, [this, ok, err, output] { appendLog(ok ? "✔ " + output : Language::tr("✘ Joining clips: ") + err); },
                                  Qt::QueuedConnection);
    });
    connect(m_joinThread, &QThread::finished, this, [this] {
        m_joinThread->deleteLater();
        m_joinThread = nullptr;
        updateProgress();
        setBusy(false);
    });
    updateProgress();
    m_joinThread->start();
}

void MainWindow::setBusy(bool busy)
{
    m_exportBtn->setEnabled(!busy);
    m_cancelBtn->setEnabled(busy);
}

void MainWindow::appendLog(const QString &s)
{
    m_log->appendPlainText(s);
    fprintf(stderr, "%s\n", qPrintable(s)); // also in the terminal the application was started from
}

#include "pdf/pdftab.h"
#include "core/i18n.h"
#include "core/iconfactory.h"
#include "core/qtcompat.h"

#include <QBuffer>
#include <QColorDialog>
#include <QComboBox>
#include <QFileDialog>
#include <QFileInfo>
#include <QFontMetricsF>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QTreeWidget>
#include <QTreeWidgetItem>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPushButton>
#include <QScrollArea>
#include <QToolBar>
#include <QToolButton>
#include <QVBoxLayout>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QDir>
#include <QSpinBox>
#include <QScrollBar>
#include <QKeySequence>
#include <QAction>
#include <QSignalBlocker>
#include <QApplication>
#include <QClipboard>
#include <QMenu>
#include <QShortcut>
#include <QGuiApplication>
#include <QFontDatabase>
#include <QGroupBox>
#include <QStack>
#include <QRegularExpression>
#include <QTimer>
#include <QtMath>
#include <QEvent>
#include <QWheelEvent>

static inline QString TR(const char *s)
{
    return I18n::instance()->tr(QString::fromUtf8(s));
}

// ===========================================================================
// PdfPageView — the page surface + annotation overlay.
//
// Annotations are stored in *PDF point* coordinates (origin bottom-left, y
// upward) so they can be baked directly into the content stream. The view
// converts between widget pixels (origin top-left) and PDF points.
//
// Interaction model:
//   * Select tool (default) -> drag selects text; click an annotation to
//     pick it up. The 8 selection handles resize it, dragging the body moves
//     it, Delete removes it.
//   * Highlight/Underline/Strike/Pen/TextBox/StickyNote/Stamp -> left-drag
//     creates an annotation of that kind. After creation the tool resets to
//     Select so the user can immediately move / resize what they just made.
// Every change (create, move, resize, delete) is pushed onto an undo stack so
// Ctrl+Z / Ctrl+Y work.
// ===========================================================================
class PdfPageView : public QWidget
{
    Q_OBJECT
public:
    enum Tool { Select, Highlight, Underline, Strike, TextBox, StickyNote, Pen, Stamp };

    struct Annotation {
        Tool tool = Select;
        QColor color;
        QVector<QPointF> points;   // PDF points (for Pen)
        QRectF rect;               // PDF points (for box tools)
        QString text;              // for TextBox / StickyNote
        QImage image;              // for Stamp / signature
        double rotation = 0.0;
    };

    struct PageState {
        QVector<Annotation> items;
    };

    explicit PdfPageView(QWidget *parent = nullptr) : QWidget(parent)
    {
        setMouseTracking(true);
        setMinimumSize(200, 200);
        setFocusPolicy(Qt::StrongFocus);
        setCursor(Qt::IBeamCursor);
    }

    void setPage(int pageIndex, double wPts, double hPts, int rotation,
                 const QImage &bg)
    {
        m_pageIndex = pageIndex;
        m_pageW = wPts; m_pageH = hPts;
        int r = rotation % 360;
        if (r < 0) r += 360;
        m_rotation = (r / 90) * 90;
        m_background = bg;
        // The background bitmap is rendered at device pixels (zoom × dpr); tag
        // it with the window's devicePixelRatio so paintEvent can blit it 1:1
        // (no secondary scaling) — that is what keeps the text crisp.
        if (!m_background.isNull()) {
            const qreal dpr = devicePixelRatioF();
            if (dpr > 0.0) m_background.setDevicePixelRatio(dpr);
        }
        clearSelection();
        m_chars.clear();
        m_pickedIndex = -1;
        updateGeometryToPage();
        update();
    }

    void setTextChars(const QVector<PdfTextChar> &chars)
    { m_chars = chars; clearSelection(); update(); }
    bool hasTextLayer() const { return !m_chars.isEmpty(); }
    int textCharCount() const { return m_chars.size(); }

    bool hasSelection() const { return m_selEnd > m_selStart; }
    QString selectedText() const
    {
        if (!hasSelection()) return QString();
        QString out; out.reserve(m_selEnd - m_selStart + 8);
        QRectF prev;
        for (int i = m_selStart; i < m_selEnd && i < m_chars.size(); ++i) {
            const PdfTextChar &c = m_chars.at(i);
            const QChar ch = c.ch ? QChar(c.ch) : QChar(' ');
            if (!prev.isNull() && !c.box.isNull()
                && !out.endsWith('\n') && !out.endsWith('\r')
                && c.box.top() > prev.bottom() - prev.height() * 0.35
                && c.box.top() > prev.top() + prev.height() * 0.55) out += '\n';
            out += ch;
            if (!c.box.isNull()) prev = c.box;
        }
        return out;
    }
    QString allText() const
    {
        QString out; out.reserve(m_chars.size() + 8);
        QRectF prev;
        for (const PdfTextChar &c : m_chars) {
            const QChar ch = c.ch ? QChar(c.ch) : QChar(' ');
            if (!prev.isNull() && !c.box.isNull()
                && !out.endsWith('\n') && !out.endsWith('\r')
                && c.box.top() > prev.top() + prev.height() * 0.55) out += '\n';
            out += ch;
            if (!c.box.isNull()) prev = c.box;
        }
        return out;
    }
    void selectAllText()
    {
        if (m_chars.isEmpty()) return;
        m_selStart = 0; m_selEnd = m_chars.size();
        update(); emit selectionChanged();
    }
    void clearSelection()
    {
        const bool had = hasSelection();
        m_selStart = m_selEnd = 0;
        m_selecting = false;
        if (had) { update(); emit selectionChanged(); }
    }
    int copySelectionToClipboard()
    {
        QString txt = selectedText();
        if (txt.isEmpty()) txt = allText();
        if (txt.isEmpty()) return 0;
        QGuiApplication::clipboard()->setText(txt);
        return txt.size();
    }

    void setScale(double s)
    { m_scale = qBound(0.05, s, 10.0); updateGeometryToPage(); update(); }
    double scale() const { return m_scale; }

    double displayWidthPts() const
    { return (m_rotation == 90 || m_rotation == 270) ? m_pageH : m_pageW; }
    double displayHeightPts() const
    { return (m_rotation == 90 || m_rotation == 270) ? m_pageW : m_pageH; }

    void setTool(Tool t)
    {
        m_tool = t; m_pickedIndex = -1;
        setCursor(t == Select ? Qt::IBeamCursor : Qt::CrossCursor);
        update();
    }
    Tool tool() const { return m_tool; }
    void setColor(const QColor &c) { m_color = c; }
    void setPlaceholderNote(const QString &s) { m_placeholder = s; update(); }

    const QVector<Annotation> &annotationsOfPage(int page) const
    {
        static const QVector<Annotation> empty;
        auto it = m_pages.constFind(page);
        return it == m_pages.constEnd() ? empty : it.value().items;
    }
    QList<int> pagesWithAnnotations() const
    {
        QList<int> out;
        for (auto it = m_pages.constBegin(); it != m_pages.constEnd(); ++it)
            if (!it.value().items.isEmpty()) out.append(it.key());
        return out;
    }
    bool hasAnyAnnotations() const
    {
        for (auto it = m_pages.constBegin(); it != m_pages.constEnd(); ++it)
            if (!it.value().items.isEmpty()) return true;
        return false;
    }
    void clearAllAnnotations()
    {
        m_pages.clear(); m_undo.clear(); m_redo.clear();
        m_pickedIndex = -1; update();
    }
    void insertAnnotationOnCurrentPage(const Annotation &a)
    {
        if (m_pageIndex < 0) return;
        pushUndoSnapshot();
        m_pages[m_pageIndex].items.append(a);
        m_pickedIndex = m_pages[m_pageIndex].items.size() - 1;
        setTool(Select);
        update();
        emit annotationsChanged();
    }

    void undo()
    {
        if (m_undo.isEmpty()) return;
        m_redo.push(takeSnapshot());
        restoreSnapshot(m_undo.pop());
        update();
        emit annotationsChanged();
    }
    void redo()
    {
        if (m_redo.isEmpty()) return;
        m_undo.push(takeSnapshot());
        restoreSnapshot(m_redo.pop());
        update();
        emit annotationsChanged();
    }
    bool canUndo() const { return !m_undo.isEmpty(); }
    bool canRedo() const { return !m_redo.isEmpty(); }

    double pageWidthPts() const { return m_pageW; }
    double pageHeightPts() const { return m_pageH; }
    int currentPageIndex() const { return m_pageIndex; }

    void setStampImage(const QImage &img) { m_stampImage = img; }

signals:
    void annotationsChanged();
    void selectionChanged();

protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::SmoothPixmapTransform, true);
        p.setRenderHint(QPainter::Antialiasing, true);
        p.fillRect(rect(), QColor(80, 80, 80));

        const QRectF pageRect = computePageRect();
        m_pageRect = pageRect;
        m_pageOrigin = pageRect.topLeft();

        p.fillRect(pageRect.translated(3, 3), QColor(50, 50, 50));
        p.fillRect(pageRect, Qt::white);

        if (!m_background.isNull()) {
            // The bitmap already carries the right devicePixelRatio and was
            // rendered at exactly pageRect's device-pixel size, so draw it
            // filling pageRect with NO secondary scaling. Disabling the smooth
            // transform here avoids the slight blur a resample would add and
            // keeps glyph edges as sharp as the PDFium (LCD) render produced.
            p.save();
            p.setRenderHint(QPainter::SmoothPixmapTransform, false);
            if (m_rotation == 0) {
                p.drawImage(pageRect, m_background);
            } else {
                p.translate(pageRect.center());
                p.rotate(m_rotation);
                QRectF src = (m_rotation == 90 || m_rotation == 270)
                                 ? QRectF(0, 0, pageRect.height(), pageRect.width())
                                 : QRectF(0, 0, pageRect.width(), pageRect.height());
                src.moveCenter(QPointF(0, 0));
                p.drawImage(src, m_background);
            }
            p.restore();
        } else {
            p.setPen(QColor(170, 170, 170));
            QFont f = p.font();
            f.setPointSizeF(qMax(7.0, qMin(16.0, pageRect.height() / 28.0)));
            p.setFont(f);
            QString note = TR("%1 × %2 pt").arg(int(m_pageW)).arg(int(m_pageH));
            if (m_rotation) note += TR("   (rotated %1°)").arg(m_rotation);
            if (!m_placeholder.isEmpty()) note += "\n\n" + m_placeholder;
            p.drawText(pageRect.adjusted(12, 12, -12, -12),
                       Qt::AlignCenter | Qt::TextWordWrap, note);
        }

        if (hasSelection()) {
            QColor sel(60, 120, 240, 90);
            p.setPen(Qt::NoPen);
            p.setBrush(sel);
            QRectF run;
            for (int i = m_selStart; i < m_selEnd && i < m_chars.size(); ++i) {
                const QRectF b = m_chars.at(i).box;
                if (b.isNull() || b.isEmpty()) continue;
                const QRectF px = boxToPx(b);
                if (run.isNull()) run = px;
                else if (qAbs(px.top() - run.top()) <= run.height() * 0.6
                         && px.left() >= run.left() - 1) run |= px;
                else { p.drawRect(run); run = px; }
            }
            if (!run.isNull()) p.drawRect(run);
            p.setBrush(Qt::NoBrush);
        }

        p.setPen(QPen(QColor(120, 120, 120)));
        p.setBrush(Qt::NoBrush);
        p.drawRect(pageRect);

        const QVector<Annotation> &list = annotationsOfPage(m_pageIndex);
        for (int i = 0; i < list.size(); ++i)
            drawAnnotation(p, list[i], i == m_pickedIndex);
        if (m_drawing) drawAnnotation(p, m_current, false);
    }

    void mousePressEvent(QMouseEvent *e) override
    {
        setFocus(Qt::MouseFocusReason);
        if (e->button() != Qt::LeftButton) { QWidget::mousePressEvent(e); return; }

        if (m_tool == Select) {
            if (m_pickedIndex >= 0) {
                const int handle = handleAt(m_pickedIndex, e->pos());
                if (handle >= 0) {
                    pushUndoSnapshot();
                    m_resizingHandle = handle;
                    m_dragStart = e->pos();
                    // Always store the NORMALIZED rect as the origin: some
                    // annotations (signatures) were created with a
                    // negative-height QRectF for convenience, which inverted
                    // the top/bottom edges in resizePicked and made the
                    // top-middle / bottom-middle handles grow instead of
                    // shrink the box.
                    m_origRect = m_pages[m_pageIndex].items[m_pickedIndex].rect
                                     .normalized();
                    m_pages[m_pageIndex].items[m_pickedIndex].rect = m_origRect;
                    return;
                }
            }
            const int hit = annotationAt(e->pos());
            if (hit >= 0) {
                m_pickedIndex = hit;
                pushUndoSnapshot();
                m_dragging = true;
                m_dragStart = e->pos();
                Annotation &a = m_pages[m_pageIndex].items[hit];
                // Same normalisation as above so dragging after picking a
                // negative-height annotation uses sane edges.
                a.rect = a.rect.normalized();
                m_origRect = a.rect; m_origPoints = a.points;
                update(); return;
            }
            m_pickedIndex = -1;
            if (m_chars.isEmpty()) { clearSelection(); return; }
            const int idx = charIndexAt(e->pos());
            m_selAnchor = idx; m_selStart = idx; m_selEnd = idx;
            m_selecting = true;
            update(); emit selectionChanged();
            return;
        }

        m_drawing = true;
        m_current = Annotation();
        m_current.tool = m_tool;
        m_current.color = m_color;
        m_current.image = m_stampImage;
        QPointF pt = toPdf(e->pos());
        if (m_tool == Pen) m_current.points.append(pt);
        else m_current.rect = QRectF(pt, pt);
    }

    void mouseMoveEvent(QMouseEvent *e) override
    {
        if (m_tool == Select && m_pickedIndex >= 0 && m_resizingHandle >= 0) {
            resizePicked(e->pos()); return;
        }
        if (m_tool == Select && m_dragging && m_pickedIndex >= 0) {
            movePicked(e->pos()); return;
        }
        if (m_selecting) {
            const int idx = charIndexAt(e->pos());
            if (idx >= m_selAnchor) {
                m_selStart = m_selAnchor;
                m_selEnd = qMin(m_chars.size(), idx + 1);
            } else {
                m_selStart = idx;
                m_selEnd = qMin(m_chars.size(), m_selAnchor + 1);
            }
            update(); emit selectionChanged();
            return;
        }
        if (m_tool == Select && !m_drawing) {
            if (m_pickedIndex >= 0) {
                const int h = handleAt(m_pickedIndex, e->pos());
                if (h >= 0) setCursor(cursorForHandle(h));
                else if (annotationAt(e->pos()) >= 0) setCursor(Qt::SizeAllCursor);
                else setCursor(Qt::IBeamCursor);
            } else if (annotationAt(e->pos()) >= 0) {
                setCursor(Qt::SizeAllCursor);
            } else setCursor(Qt::IBeamCursor);
        }
        if (!m_drawing) return;
        QPointF pt = toPdf(e->pos());
        if (m_tool == Pen) m_current.points.append(pt);
        else m_current.rect.setBottomRight(pt);
        update();
    }

    void mouseReleaseEvent(QMouseEvent *e) override
    {
        if (m_tool == Select) {
            if (m_resizingHandle >= 0) { m_resizingHandle = -1; emit annotationsChanged(); return; }
            if (m_dragging) { m_dragging = false; emit annotationsChanged(); return; }
            if (m_selecting) { m_selecting = false; emit selectionChanged(); return; }
        }
        if (!m_drawing) return;
        m_drawing = false;
        QPointF pt = toPdf(e->pos());

        if (m_tool == TextBox || m_tool == StickyNote) {
            bool ok = false;
            QString txt = QInputDialog::getText(this, TR("Text"),
                TR("Enter annotation text:"), QLineEdit::Normal, QString(), &ok);
            if (!ok || txt.isEmpty()) { update(); return; }
            m_current.text = txt;
            if (m_current.rect.width() < 5) {
                if (m_tool == StickyNote)
                    m_current.rect = QRectF(pt.x(), pt.y() + 20, 24, 24);
                else
                    m_current.rect = QRectF(pt.x(), pt.y() + 20, 200, 60);
            }
        }
        if (m_tool == Stamp && m_current.image.isNull()) { update(); return; }
        if (m_tool != Pen) {
            m_current.rect = m_current.rect.normalized();
            if (m_current.rect.width() < 2 && m_current.rect.height() < 2
                && m_tool != StickyNote && m_tool != TextBox) { update(); return; }
        } else if (m_current.points.size() < 2) { update(); return; }

        pushUndoSnapshot();
        m_pages[m_pageIndex].items.append(m_current);
        m_pickedIndex = m_pages[m_pageIndex].items.size() - 1;
        setTool(Select);
        emit annotationsChanged();
        update();
    }

    void mouseDoubleClickEvent(QMouseEvent *e) override
    {
        if (m_tool != Select || m_chars.isEmpty()) {
            QWidget::mouseDoubleClickEvent(e); return;
        }
        const int hit = annotationAt(e->pos());
        if (hit >= 0) {
            Annotation &a = m_pages[m_pageIndex].items[hit];
            if (a.tool == TextBox || a.tool == StickyNote) {
                bool ok = false;
                QString txt = QInputDialog::getMultiLineText(
                    this, TR("Edit Text"), TR("Edit annotation text:"), a.text, &ok);
                if (ok) {
                    pushUndoSnapshot();
                    a.text = txt;
                    emit annotationsChanged();
                    update();
                }
                return;
            }
        }
        const int idx = charIndexAt(e->pos());
        if (idx < 0 || idx >= m_chars.size()) return;
        auto isWordChar = [this](int i) {
            if (i < 0 || i >= m_chars.size()) return false;
            const QChar c(m_chars.at(i).ch);
            return c.isLetterOrNumber() || c == '_';
        };
        if (!isWordChar(idx)) { m_selStart = idx; m_selEnd = idx + 1; }
        else {
            int a = idx, b = idx;
            while (isWordChar(a - 1)) --a;
            while (isWordChar(b + 1)) ++b;
            m_selStart = a; m_selEnd = b + 1;
        }
        m_selAnchor = m_selStart;
        update(); emit selectionChanged();
    }

    void keyPressEvent(QKeyEvent *e) override
    {
        if (e->matches(QKeySequence::Copy)) { copySelectionToClipboard(); e->accept(); return; }
        if (e->matches(QKeySequence::SelectAll)) { selectAllText(); e->accept(); return; }
        if (e->key() == Qt::Key_Escape) {
            if (m_pickedIndex >= 0) { m_pickedIndex = -1; update(); e->accept(); return; }
            if (hasSelection()) { clearSelection(); e->accept(); return; }
        }
        if ((e->key() == Qt::Key_Delete || e->key() == Qt::Key_Backspace)
            && m_pickedIndex >= 0) {
            pushUndoSnapshot();
            auto &list = m_pages[m_pageIndex].items;
            list.removeAt(m_pickedIndex);
            m_pickedIndex = -1;
            update(); emit annotationsChanged();
            e->accept(); return;
        }
        QWidget::keyPressEvent(e);
    }

private:
    QRectF computePageRect() const
    {
        QRectF r(0, 0, displayWidthPts() * m_scale, displayHeightPts() * m_scale);
        r.moveCenter(QPointF(width() / 2.0,
                             qMax(r.height() / 2.0 + 10, height() / 2.0)));
        return r;
    }
    void updateGeometryToPage()
    {
        int w = int(displayWidthPts() * m_scale) + 40;
        int h = int(displayHeightPts() * m_scale) + 40;
        setMinimumSize(qMax(200, w), qMax(200, h));
        resize(minimumSize());
    }
    QPointF toPdf(const QPoint &px) const
    {
        double x = (px.x() - m_pageOrigin.x()) / m_scale;
        double yTop = (px.y() - m_pageOrigin.y()) / m_scale;
        double y = m_pageH - yTop;
        return QPointF(x, y);
    }
    QPointF toPx(const QPointF &pt) const
    {
        return QPointF(m_pageOrigin.x() + pt.x() * m_scale,
                       m_pageOrigin.y() + (m_pageH - pt.y()) * m_scale);
    }
    QRectF pdfRectToPx(const QRectF &r) const
    {
        QRectF rc(toPx(QPointF(r.left(), r.top())),
                  toPx(QPointF(r.right(), r.bottom())));
        return rc.normalized();
    }
    QRectF boxToPx(const QRectF &box) const
    {
        return QRectF(m_pageOrigin.x() + box.x() * m_scale,
                      m_pageOrigin.y() + box.y() * m_scale,
                      box.width() * m_scale,
                      box.height() * m_scale);
    }
    QPointF toPageTopLeft(const QPoint &px) const
    {
        return QPointF((px.x() - m_pageOrigin.x()) / m_scale,
                       (px.y() - m_pageOrigin.y()) / m_scale);
    }
    int charIndexAt(const QPoint &px) const
    {
        if (m_chars.isEmpty()) return 0;
        const QPointF p = toPageTopLeft(px);
        int best = -1; double bestScore = 0;
        for (int i = 0; i < m_chars.size(); ++i) {
            const QRectF b = m_chars.at(i).box;
            if (b.isNull() || b.isEmpty()) continue;
            if (b.contains(p)) return i;
            const double dx = (p.x() < b.left())  ? b.left() - p.x()
                            : (p.x() > b.right()) ? p.x() - b.right() : 0.0;
            const double dy = (p.y() < b.top())    ? b.top() - p.y()
                            : (p.y() > b.bottom()) ? p.y() - b.bottom() : 0.0;
            const double score = dx + dy * 6.0;
            if (best < 0 || score < bestScore) { best = i; bestScore = score; }
        }
        return best < 0 ? 0 : best;
    }
    int annotationAt(const QPoint &px) const
    {
        const QVector<Annotation> &list = annotationsOfPage(m_pageIndex);
        for (int i = list.size() - 1; i >= 0; --i) {
            const Annotation &a = list[i];
            QRectF bb = pxBoundingRect(a);
            if (a.tool == StickyNote && bb.width() < 24) bb.setWidth(24);
            if (a.tool == StickyNote && bb.height() < 24) bb.setHeight(24);
            if (bb.adjusted(-3, -3, 3, 3).contains(px)) return i;
        }
        return -1;
    }
    QRectF pxBoundingRect(const Annotation &a) const
    {
        if (a.tool == Pen) {
            if (a.points.isEmpty()) return QRectF();
            QRectF bb;
            for (const QPointF &p : a.points) {
                QPointF q = toPx(p);
                if (bb.isNull()) bb = QRectF(q, QSizeF(1, 1));
                else bb = bb.united(QRectF(q, QSizeF(1, 1)));
            }
            return bb.adjusted(-4, -4, 4, 4);
        }
        return pdfRectToPx(a.rect);
    }
    int handleAt(int annotIndex, const QPoint &px) const
    {
        const QVector<Annotation> &list = annotationsOfPage(m_pageIndex);
        if (annotIndex < 0 || annotIndex >= list.size()) return -1;
        const QRectF bb = pxBoundingRect(list[annotIndex]);
        const QPointF handles[8] = {
            bb.topLeft(), QPointF(bb.center().x(), bb.top()), bb.topRight(),
            QPointF(bb.right(), bb.center().y()),
            bb.bottomRight(), QPointF(bb.center().x(), bb.bottom()),
            bb.bottomLeft(), QPointF(bb.left(), bb.center().y()),
        };
        const double r = 5.5;
        for (int i = 0; i < 8; ++i)
            if ((QPointF(px) - handles[i]).manhattanLength() <= r * 2) return i;
        return -1;
    }
    Qt::CursorShape cursorForHandle(int h) const
    {
        switch (h) {
        case 0: case 4: return Qt::SizeFDiagCursor;
        case 2: case 6: return Qt::SizeBDiagCursor;
        case 1: case 5: return Qt::SizeVerCursor;
        case 3: case 7: return Qt::SizeHorCursor;
        default: return Qt::ArrowCursor;
        }
    }
    void movePicked(const QPoint &pos)
    {
        auto &a = m_pages[m_pageIndex].items[m_pickedIndex];
        const QPointF dpx(pos - m_dragStart);
        const double dx = dpx.x() / m_scale;
        const double dy = -dpx.y() / m_scale;
        if (a.tool == Pen) {
            a.points.clear();
            for (const QPointF &p : m_origPoints)
                a.points.append(QPointF(p.x() + dx, p.y() + dy));
        } else a.rect = m_origRect.translated(dx, dy);
        update();
    }
    void resizePicked(const QPoint &pos)
    {
        // The stored QRectF uses PDF coordinates (y points UP), so:
        //   rect.top()    = min y = visual BOTTOM edge on screen
        //   rect.bottom() = max y = visual TOP edge on screen
        // The widget drag deltas are in screen space (y DOWN), so:
        //   wdx > 0  → cursor moved right    → visual-right edge moves right
        //   wdy > 0  → cursor moved down     → visual-top edge moves down (shrinks)
        // Earlier the code used y-up deltas here, which inverted every
        // vertical handle so the top/bottom handles grew the box when
        // dragged inward. The axis is now mapped straight from the widget
        // delta so that dragging a handle INTO the box always shrinks it
        // and dragging AWAY always grows it.
        auto &a = m_pages[m_pageIndex].items[m_pickedIndex];
        if (a.tool == Pen) return;
        const QPointF dpx(pos - m_dragStart);
        const double wdx = dpx.x() / m_scale;
        const double wdy = dpx.y() / m_scale;
        QRectF r = m_origRect;
        double left   = r.left();      // PDF min-x = visual left
        double right  = r.right();     // PDF max-x = visual right
        double top    = r.top();       // PDF min-y = visual BOTTOM edge
        double bottom = r.bottom();    // PDF max-y = visual TOP edge
        switch (m_resizingHandle) {
        case 0: left  += wdx; bottom -= wdy; break;   // top-left   (visual TL)
        case 1:               bottom -= wdy; break;   // top-middle
        case 2: right += wdx; bottom -= wdy; break;   // top-right
        case 3: right += wdx;                 break;  // right-middle
        case 4: right += wdx; top    -= wdy; break;   // bottom-right (visual BR)
        case 5:               top    -= wdy; break;   // bottom-middle
        case 6: left  += wdx; top    -= wdy; break;   // bottom-left
        case 7: left  += wdx;                 break;  // left-middle
        default: break;
        }
        a.rect = QRectF(QPointF(left, top), QPointF(right, bottom));
        update();
    }
    void drawAnnotation(QPainter &p, const Annotation &a, bool picked) const
    {
        p.save();
        switch (a.tool) {
        case Highlight: {
            QColor c = a.color; c.setAlpha(110);
            p.fillRect(pdfRectToPx(a.rect), c);
            break;
        }
        case Underline:
        case Strike: {
            QRectF r = pdfRectToPx(a.rect);
            double y = (a.tool == Underline) ? r.bottom() : r.center().y();
            p.setPen(QPen(a.color, 2));
            p.drawLine(QPointF(r.left(), y), QPointF(r.right(), y));
            break;
        }
        case Pen: {
            p.setPen(QPen(a.color, 2, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
            QPainterPath path;
            for (int i = 0; i < a.points.size(); ++i) {
                QPointF q = toPx(a.points[i]);
                if (i == 0) path.moveTo(q); else path.lineTo(q);
            }
            p.drawPath(path);
            break;
        }
        case TextBox: {
            QRectF r = pdfRectToPx(a.rect);
            p.setPen(QPen(a.color.isValid() ? a.color : QColor(0, 0, 0), 1));
            p.setBrush(QColor(255, 255, 255, 180));
            p.drawRect(r);
            p.setBrush(Qt::NoBrush);
            p.setPen(QColor(0, 0, 0));
            QFont f = p.font();
            f.setPointSizeF(qMax(8.0, 11.0 * m_scale));
            p.setFont(f);
            p.drawText(r.adjusted(4, 2, -4, -2), Qt::AlignLeft | Qt::TextWordWrap, a.text);
            break;
        }
        case StickyNote: {
            QRectF r = pdfRectToPx(a.rect);
            if (r.width() < 18) r.setWidth(18);
            if (r.height() < 18) r.setHeight(18);
            QRectF icon(r.topLeft(), QSizeF(20, 20));
            p.setBrush(QColor(255, 220, 90));
            p.setPen(QPen(QColor(180, 150, 0)));
            p.drawRect(icon);
            p.setPen(QColor(90, 70, 0));
            p.drawText(icon, Qt::AlignCenter, QStringLiteral("✎"));
            if (!a.text.isEmpty()) {
                QRectF body(icon.right() + 4, icon.top(),
                            qMax(60.0, r.width() - icon.width() - 4),
                            qMax(20.0, r.height()));
                p.setBrush(QColor(255, 245, 190, 230));
                p.setPen(QPen(QColor(200, 170, 40), 1));
                p.drawRect(body);
                p.setPen(QColor(50, 40, 0));
                QFont f = p.font();
                f.setPointSizeF(qMax(8.0, 10.0 * m_scale));
                p.setFont(f);
                p.drawText(body.adjusted(4, 2, -4, -2),
                           Qt::AlignLeft | Qt::TextWordWrap, a.text);
            }
            break;
        }
        case Stamp: {
            if (!a.image.isNull()) p.drawImage(pdfRectToPx(a.rect), a.image);
            break;
        }
        default: break;
        }
        p.restore();

        if (picked) {
            QRectF bb = pxBoundingRect(a);
            QPen dash(QColor(30, 100, 220), 1, Qt::DashLine);
            p.save();
            p.setPen(dash);
            p.setBrush(Qt::NoBrush);
            p.drawRect(bb);
            const QPointF handles[8] = {
                bb.topLeft(), QPointF(bb.center().x(), bb.top()), bb.topRight(),
                QPointF(bb.right(), bb.center().y()),
                bb.bottomRight(), QPointF(bb.center().x(), bb.bottom()),
                bb.bottomLeft(), QPointF(bb.left(), bb.center().y()),
            };
            p.setPen(QPen(QColor(30, 100, 220)));
            p.setBrush(Qt::white);
            for (const QPointF &h : handles)
                p.drawRect(QRectF(h.x() - 3.5, h.y() - 3.5, 7, 7));
            p.restore();
        }
    }

    struct Snapshot {
        QHash<int, PageState> pages;
        int currentPage = -1;
        int picked = -1;
    };
    Snapshot takeSnapshot() const
    { Snapshot s; s.pages = m_pages; s.currentPage = m_pageIndex; s.picked = m_pickedIndex; return s; }
    void restoreSnapshot(const Snapshot &s)
    { m_pages = s.pages; m_pickedIndex = s.picked; }
    void pushUndoSnapshot()
    {
        if (m_undo.size() >= 128) m_undo.remove(0, 1);
        m_undo.push(takeSnapshot());
        m_redo.clear();
    }

    double m_pageW = 612, m_pageH = 792;
    int m_rotation = 0;
    double m_scale = 1.0;
    int m_pageIndex = -1;
    QImage m_background;
    QPointF m_pageOrigin;
    QRectF m_pageRect;
    QString m_placeholder;

    Tool m_tool = Select;
    QColor m_color = QColor(255, 220, 0);
    QImage m_stampImage;

    bool m_drawing = false;
    Annotation m_current;

    QHash<int, PageState> m_pages;
    QStack<Snapshot> m_undo;
    QStack<Snapshot> m_redo;

    int m_pickedIndex = -1;
    bool m_dragging = false;
    int m_resizingHandle = -1;
    QPoint m_dragStart;
    QRectF m_origRect;
    QVector<QPointF> m_origPoints;

    QVector<PdfTextChar> m_chars;
    int m_selStart = 0;
    int m_selEnd = 0;
    int m_selAnchor = 0;
    bool m_selecting = false;
};

// ===========================================================================
// Helpers: rasterise text to a transparent QImage for CJK-safe PDF baking.
// ===========================================================================
namespace {

QFont pickCJKFont(double pointSize, bool bold = false)
{
    static const QStringList candidates = {
        QStringLiteral("Microsoft YaHei UI"), QStringLiteral("Microsoft YaHei"),
        QStringLiteral("SimHei"), QStringLiteral("SimSun"),
        QStringLiteral("Noto Sans CJK SC"), QStringLiteral("Noto Sans SC"),
        QStringLiteral("PingFang SC"), QStringLiteral("Hiragino Sans GB"),
        QStringLiteral("Arial Unicode MS"),
    };
    QFont f;
    const QStringList families = QFontDatabase::families();
    for (const QString &name : candidates) {
        if (families.contains(name, Qt::CaseInsensitive)) {
            f.setFamily(name); break;
        }
    }
    f.setPointSizeF(pointSize);
    f.setBold(bold);
    f.setHintingPreference(QFont::PreferFullHinting);
    f.setStyleStrategy(QFont::PreferAntialias);
    return f;
}

QImage renderTextToImage(const QString &text, QFont font, const QColor &color,
                         double maxWidthPts, int flags)
{
    const double k = 2.5;
    QFontMetricsF fm(font);
    QRectF br = fm.boundingRect(
        QRectF(0, 0, maxWidthPts > 0 ? maxWidthPts : 10000, 0), flags, text);
    if (br.width() < 2) br.setWidth(fm.horizontalAdvance(text) + 2);
    if (br.height() < 2) br.setHeight(fm.height());

    const int w = qMax(1, int(std::ceil(br.width()  * k)));
    const int h = qMax(1, int(std::ceil(br.height() * k)));
    QImage img(w, h, QImage::Format_ARGB32_Premultiplied);
    img.fill(Qt::transparent);

    QFont scaled = font;
    scaled.setPointSizeF(font.pointSizeF() * k);
    QPainter p(&img);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setRenderHint(QPainter::TextAntialiasing, true);
    p.setFont(scaled);
    p.setPen(color);
    p.drawText(img.rect(), flags, text);
    p.end();
    return img;
}

QImage renderWatermarkToImage(const QString &text, double pageWpts, double pageHpts,
                              double fontSize, const QColor &color, double opacity,
                              double angleDeg = -45.0)
{
    // Match the image-editor text-watermark look: the string is TILED in a
    // repeating grid across the whole page at the chosen angle (instead of a
    // single centred label), with a comparable font size. The grid is drawn
    // in the rotated coordinate space and spans a generous range so every
    // direction (horizontal / vertical / the two diagonals) fully covers the
    // page.
    const double k = 2.0;                 // super-sample for crisp text
    const int W = qMax(1, int(pageWpts * k));
    const int H = qMax(1, int(pageHpts * k));
    QImage img(W, H, QImage::Format_ARGB32_Premultiplied);
    img.fill(Qt::transparent);
    QPainter p(&img);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setRenderHint(QPainter::TextAntialiasing, true);

    QColor c = color; c.setAlphaF(opacity);
    p.setPen(c);
    // Font size scaled to the page like the image editor (~page width / 16),
    // but never smaller than the caller's requested size.
    QFont f = pickCJKFont(qMax(fontSize, pageWpts / 16.0) * k, true);
    p.setFont(f);

    QFontMetricsF fm(f);
    const double textW = fm.horizontalAdvance(text);
    const double textH = fm.height();
    // Horizontal gap between tiles ~ one-and-a-half text widths; vertical gap
    // ~ six line heights (same feel as the image editor's step = size*6).
    const double stepX = qMax(40.0, textW * 1.6);
    const double stepY = qMax(40.0, textH * 2.5);

    p.translate(W / 2.0, H / 2.0);
    p.rotate(angleDeg);           // direction chosen by the user

    // Tile over a range large enough that, after rotation, the grid still
    // covers the whole (un-rotated) page for any angle.
    const double span = (W + H);
    for (double y = -span; y < span; y += stepY)
        for (double x = -span; x < span; x += stepX)
            p.drawText(QPointF(x, y), text);
    p.end();
    // stampQImage places this bitmap into PDF content space, which flips the
    // Y axis — that mirror would otherwise turn the (correctly oriented)
    // horizontal text upside-down. Pre-flip vertically here so the on-page
    // result reads the right way up for every direction.
    return tpFlipped(img, Qt::Vertical);
}

// Ask the user for the watermark direction and return the rotation angle in
// degrees (clockwise-positive, matching QPainter::rotate). Returns true on OK.
//   横向 Horizontal   =   0°
//   竖向 Vertical     = -90°
//   左斜上 Diagonal ↖ =  30°
//   右斜上 Diagonal ↗ = -30°  (the classic diagonal watermark)
static bool askPdfWatermarkAngle(QWidget *parent, double *angleOut)
{
    // Route through the project's runtime translator (TR / I18n) so the
    // dialog follows the selected UI language like everything else.
    const QStringList dirs = {
        TR("Horizontal"),
        TR("Vertical"),
        TR("Diagonal up-left"),
        TR("Diagonal up-right"),
    };
    bool ok = false;
    const QString choice = QInputDialog::getItem(
        parent, TR("Watermark Direction"),
        TR("Direction:"), dirs, 3 /*default: up-right*/, false, &ok);
    if (!ok) return false;
    const int idx = dirs.indexOf(choice);
    // Angles are passed to QPainter::rotate in renderWatermarkToImage, which
    // paints the page bitmap in a TOP-LEFT origin (y grows DOWN). To make the
    // visual direction match the menu label we use the SAME mapping the image
    // editor uses (which draws in the same top-left space), so the two engines
    // are consistent:
    //   Horizontal      =   0°
    //   Vertical        =  90°  (reads bottom-to-top)
    //   Diagonal up-left  (↖) =  45°
    //   Diagonal up-right (↗) = -45°
    // The watermark bitmap is pre-flipped vertically in renderWatermarkToImage
    // to cancel the PDF-content Y-flip, so these angles are now the natural,
    // image-editor-consistent mapping and the on-page result matches the label
    // (orientation AND up-right reading) for every direction.
    switch (idx) {
    case 0: *angleOut = 0.0;   break;   // Horizontal
    case 1: *angleOut = 90.0;  break;   // Vertical
    case 2: *angleOut = 45.0;  break;   // up-left ↖
    case 3: *angleOut = -45.0; break;   // up-right ↗
    default: *angleOut = -45.0; break;
    }
    return true;
}

} // namespace

// ===========================================================================
// PdfTab
// ===========================================================================
PdfTab::PdfTab(QWidget *parent) : QWidget(parent)
{
    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(0);

    m_tb = new QToolBar(this);
    QToolBar *tb = m_tb;
    // The top toolbar uses icon-only buttons; each button's full name still
    // appears as its tooltip and follows the UI language live.
    tb->setToolButtonStyle(Qt::ToolButtonIconOnly);
    tb->setIconSize(QSize(20, 20));

    auto addBtn = [&](const char *src, auto slot) {
        QIcon icon = IconFactory::makeToolIcon(QString::fromUtf8(src),
                                               palette().windowText().color());
        QAction *a = icon.isNull() ? tb->addAction(TR(src))
                                   : tb->addAction(icon, TR(src));
        a->setToolTip(TR(src));
        m_actionSources.insert(a, QByteArray(src));
        // Toolbar is ToolButtonIconOnly so the label is suppressed on buttons
        // that *do* have an icon. Buttons whose icon factory returned a blank
        // QIcon (unknown name) keep the text label as a safety net.
        if (!icon.isNull()) m_tooltipOnly.append(a);
        connect(a, &QAction::triggered, this, slot);
        return a;
    };
    // The original "glyph" buttons (⏮◀▶⏭ etc.) now get real icons too; the
    // glyph string is dropped in favour of the factory output, and the full
    // name goes to the tooltip.
    auto addGlyphBtn = [&](const QString & /*glyph*/, const char *src, auto slot) {
        QIcon icon = IconFactory::makeToolIcon(QString::fromUtf8(src),
                                               palette().windowText().color());
        QAction *a = icon.isNull() ? tb->addAction(TR(src))
                                   : tb->addAction(icon, TR(src));
        a->setToolTip(TR(src));
        m_actionSources.insert(a, QByteArray(src));
        m_tooltipOnly.append(a);
        connect(a, &QAction::triggered, this, slot);
        return a;
    };

    // --- Top toolbar: Save (first) / Undo / Redo / nav / zoom / text copy --
    m_actSave = addBtn("Save", &PdfTab::saveFromToolbar);
    m_actSave->setShortcut(QKeySequence::Save);
    m_actSave->setShortcutContext(Qt::WidgetWithChildrenShortcut);

    m_actUndo = addBtn("Undo", &PdfTab::annotUndo);
    m_actUndo->setShortcut(QKeySequence::Undo);
    m_actUndo->setShortcutContext(Qt::WidgetWithChildrenShortcut);
    m_actRedo = addBtn("Redo", &PdfTab::annotRedo);
    m_actRedo->setShortcut(QKeySequence::Redo);
    m_actRedo->setShortcutContext(Qt::WidgetWithChildrenShortcut);
    tb->addSeparator();

    m_actFirst = addGlyphBtn(QStringLiteral("⏮"), "First Page", &PdfTab::firstPage);
    m_actPrev  = addGlyphBtn(QStringLiteral("◀"), "Previous Page", &PdfTab::prevPage);
    m_actPrev->setShortcut(QKeySequence(Qt::Key_PageUp));

    m_pageSpin = new QSpinBox(tb);
    m_pageSpin->setRange(1, 1);
    m_pageSpin->setMaximumWidth(64);
    m_pageSpin->setAlignment(Qt::AlignRight);
    m_pageSpin->setToolTip(TR("Go to page"));
    connect(m_pageSpin, &QSpinBox::valueChanged, this, &PdfTab::onPageSpinChanged);
    tb->addWidget(m_pageSpin);

    m_pageTotal = new QLabel(QStringLiteral(" / 0 "), tb);
    tb->addWidget(m_pageTotal);

    m_actNext = addGlyphBtn(QStringLiteral("▶"), "Next Page", &PdfTab::nextPage);
    m_actNext->setShortcut(QKeySequence(Qt::Key_PageDown));
    m_actLast = addGlyphBtn(QStringLiteral("⏭"), "Last Page", &PdfTab::lastPage);
    tb->addSeparator();

    m_actZoomOut = addGlyphBtn(QStringLiteral("－"), "Zoom Out", &PdfTab::zoomOut);
    m_zoomLabel = new QLabel(QStringLiteral(" 100% "), tb);
    m_zoomLabel->setMinimumWidth(52);
    m_zoomLabel->setAlignment(Qt::AlignCenter);
    tb->addWidget(m_zoomLabel);
    m_actZoomIn   = addGlyphBtn(QStringLiteral("＋"), "Zoom In", &PdfTab::zoomIn);
    m_actZoomReset = addBtn("Actual Size", &PdfTab::zoomReset);
    m_actFitWidth  = addBtn("Fit Width", &PdfTab::fitWidth);
    m_actFitPage   = addBtn("Fit Page", &PdfTab::fitPage);
    tb->addSeparator();

    m_actCopyText = addBtn("Copy Text", &PdfTab::copySelectedText);
    m_actCopyText->setShortcut(QKeySequence::Copy);
    m_actCopyText->setShortcutContext(Qt::WidgetWithChildrenShortcut);
    m_actSelectAllText = addBtn("Select All Text", &PdfTab::selectAllText);
    m_actSelectAllText->setShortcut(QKeySequence::SelectAll);
    m_actSelectAllText->setShortcutContext(Qt::WidgetWithChildrenShortcut);
    m_actCopyPageText = addBtn("Copy Page Text", &PdfTab::copyPageText);

    root->addWidget(tb);

    // --- Side toolbar on the right, mirroring the image editor's layout ---
    // The side panel keeps the rest of the buttons grouped by category
    // (Annotate / Pages / More) so the top toolbar stays short.
    // Each side button stores its source string in m_sideBtnSources (a
    // QPushButton-keyed container) so retranslate() can update its text when
    // the UI language changes; we deliberately do NOT use a QAction-based
    // tracking scheme that mixed real toolbar QActions with button-parented
    // dummy QActions (that caused intermittent crashes on PDF open).
    auto *sideBar = new QWidget(this);
    sideBar->setFixedWidth(200);
    auto *sl = new QVBoxLayout(sideBar);
    sl->setContentsMargins(6, 6, 6, 6);
    sl->setSpacing(6);

    // Side-panel buttons use icon + text so they stay readable even on a
    // narrow column; tooltip still shows the full name (handy when the
    // current UI language produces a slightly truncated label).
    auto addSideBtn = [&](QVBoxLayout *gv, const char *src, auto slot) {
        QIcon icon = IconFactory::makeToolIcon(QString::fromUtf8(src),
                                               palette().windowText().color());
        auto *btn = new QPushButton(TR(src), sideBar);
        if (!icon.isNull()) {
            btn->setIcon(icon);
            btn->setIconSize(QSize(18, 18));
        }
        btn->setToolTip(TR(src));
        btn->setStyleSheet("text-align: left; padding: 3px 6px;");
        m_sideBtnSources.insert(btn, QByteArray(src));
        connect(btn, &QPushButton::clicked, this, slot);
        gv->addWidget(btn);
        return btn;
    };

    m_annotGroup = new QGroupBox(TR("Annotate"), sideBar);
    auto *av = new QVBoxLayout(m_annotGroup);
    av->setSpacing(4);
    addSideBtn(av, "Select", &PdfTab::setToolSelect);
    addSideBtn(av, "Highlight", &PdfTab::setToolHighlight);
    addSideBtn(av, "Underline", &PdfTab::setToolUnderline);
    addSideBtn(av, "Strike", &PdfTab::setToolStrike);
    addSideBtn(av, "Text Box", &PdfTab::setToolTextBox);
    addSideBtn(av, "Sticky Note", &PdfTab::setToolStickyNote);
    addSideBtn(av, "Pen", &PdfTab::setToolPen);
    addSideBtn(av, "Stamp", &PdfTab::setToolStamp);
    addSideBtn(av, "Color...", &PdfTab::pickAnnotColor);
    // "Box Width..." side button temporarily disabled while we investigate a
    // crash on PDF open — the picker slot is still wired (menu/shortcut can
    // still access it), we're only skipping the side-panel entry.
    //addSideBtn(av, "Box Width...", &PdfTab::pickTextBoxLineWidth);
    sl->addWidget(m_annotGroup);

    m_pagesGroup = new QGroupBox(TR("Pages"), sideBar);
    auto *pv = new QVBoxLayout(m_pagesGroup);
    pv->setSpacing(4);
    addSideBtn(pv, "Merge", &PdfTab::mergePdf);
    addSideBtn(pv, "Split", &PdfTab::splitPdf);
    addSideBtn(pv, "Delete Page", &PdfTab::deleteCurrentPage);
    addSideBtn(pv, "Insert", &PdfTab::insertPages);
    addSideBtn(pv, "Extract", &PdfTab::extractPages);
    addSideBtn(pv, "Rotate Left", &PdfTab::rotateCurrentLeft);
    addSideBtn(pv, "Rotate Right", &PdfTab::rotateCurrentRight);
    addSideBtn(pv, "Move Up", &PdfTab::movePageUp);
    addSideBtn(pv, "Move Down", &PdfTab::movePageDown);
    sl->addWidget(m_pagesGroup);

    m_moreGroup = new QGroupBox(TR("More"), sideBar);
    auto *mv = new QVBoxLayout(m_moreGroup);
    mv->setSpacing(4);
    addSideBtn(mv, "Sign (draw)", &PdfTab::drawSignature);
    addSideBtn(mv, "Sign (image)", &PdfTab::imageSignature);
    addSideBtn(mv, "To Images", &PdfTab::exportToImages);
    addSideBtn(mv, "To Word", &PdfTab::exportToWord);
    addSideBtn(mv, "Compress", &PdfTab::compressPdf);
    addSideBtn(mv, "Text WM", &PdfTab::addTextWatermark);
    addSideBtn(mv, "Image WM", &PdfTab::addImageWatermark);
    addSideBtn(mv, "Password", &PdfTab::setOpenPassword);
    addSideBtn(mv, "Fill Form", &PdfTab::fillForms);
    sl->addWidget(m_moreGroup);

    sl->addStretch(1);

    m_sideScroll = new QScrollArea(this);
    m_sideScroll->setWidgetResizable(true);
    m_sideScroll->setWidget(sideBar);
    // The action side-panel is shortened to HALF of its former width (was
    // 220 px -> now 110 px) per the layout request; the inner sideBar widget
    // follows so the grouped buttons reflow into the narrower column.
    // Toolbar width increased by 1/3 (110 -> ~147px) so the grouped action
    // buttons and their labels fit more comfortably.
    m_sideScroll->setFixedWidth(147);
    sideBar->setFixedWidth(141);
    m_sideScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);

    // --- Middle row layout (left -> right) --------------------------------
    //   [ tools ]  [ outline / bookmarks ]  [ page view (stretch, scrollbar) ]
    // Per the layout request the action tool column moved to the FAR LEFT,
    // then the bookmarks tree, then the page view whose own vertical
    // scrollbar on the right flips through the whole document page by page.
    auto *mid = new QHBoxLayout();
    mid->setContentsMargins(0, 0, 0, 0);

    // Far left: the action tool column.
    mid->addWidget(m_sideScroll);

    // Then: bookmarks / outline navigation.
    m_outline = new QTreeWidget(this);
    m_outline->setHeaderHidden(true);
    m_outline->setFixedWidth(220);
    m_outline->setExpandsOnDoubleClick(true);
    // Collapsed by default (the user expands branches themselves).
    m_outline->setItemsExpandable(true);
    connect(m_outline, &QTreeWidget::itemClicked, this,
            [this](QTreeWidgetItem *it, int) {
        if (!it) return;
        bool ok = false;
        const int pg = it->data(0, Qt::UserRole).toInt(&ok);
        if (ok && pg >= 0 && pg < pageCount())
            showPage(pg);
    });
    mid->addWidget(m_outline);

    m_scroll = new QScrollArea(this);
    m_scroll->setWidgetResizable(false);
    m_scroll->setAlignment(Qt::AlignCenter);
    m_view = new PdfPageView(m_scroll);
    connect(m_view, &PdfPageView::annotationsChanged, this, &PdfTab::onOverlayChanged);
    connect(m_view, &PdfPageView::selectionChanged, this, &PdfTab::onSelectionChanged);
    m_view->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_view, &QWidget::customContextMenuRequested,
            this, &PdfTab::onViewContextMenu);
    m_scroll->setWidget(m_view);
    // Cross-page scrolling: when the vertical scrollbar is dragged (or wheeled)
    // past the top/bottom of the current page, flip to the previous/next page
    // so the single document scrollbar steps through the whole file. The view
    // installs an event filter on the scrollbar/viewport (see eventFilter).
    m_scroll->verticalScrollBar()->installEventFilter(this);
    m_scroll->viewport()->installEventFilter(this);
    mid->addWidget(m_scroll, 1);

    // The thumbnail strip was removed per the request to use a single
    // document scrollbar for navigation; m_thumbs stays null and all code
    // that touches it is null-guarded.
    m_thumbs = nullptr;

    auto *midWrap = new QWidget(this);
    midWrap->setLayout(mid);
    root->addWidget(midWrap, 1);

    m_info = new QLabel(this);
    m_info->setContentsMargins(6, 2, 6, 2);
    root->addWidget(m_info);

    connect(I18n::instance(), &I18n::languageChanged,
            this, [this](const QString &) { retranslate(); });

    updateNavState();
    onSelectionChanged();
    onOverlayChanged();
}

PdfTab::~PdfTab()
{
    if (!m_renderTempPath.isEmpty())
        QFile::remove(m_renderTempPath);
}

bool PdfTab::eventFilter(QObject *watched, QEvent *event)
{
    if (!m_scroll || pageCount() <= 1)
        return QWidget::eventFilter(watched, event);

    QScrollBar *vb = m_scroll->verticalScrollBar();

    // Mouse-wheel over the page: when already at the top/bottom of the current
    // page and the user keeps wheeling in that direction, flip to the
    // adjacent page and land at its opposite edge — a continuous, document-
    // wide feel from a single scrollbar.
    if (event->type() == QEvent::Wheel
        && (watched == m_scroll->viewport() || watched == vb)) {
        auto *we = static_cast<QWheelEvent *>(event);
        const int dy = we->angleDelta().y();
        if (dy < 0 && vb->value() >= vb->maximum() && m_currentPage < pageCount() - 1) {
            showPage(m_currentPage + 1);
            vb->setValue(vb->minimum());    // top of the new page
            return true;
        }
        if (dy > 0 && vb->value() <= vb->minimum() && m_currentPage > 0) {
            showPage(m_currentPage - 1);
            vb->setValue(vb->maximum());    // bottom of the new page
            return true;
        }
        return QWidget::eventFilter(watched, event);
    }

    return QWidget::eventFilter(watched, event);
}

QString PdfTab::pageTextOf(int index) const
{
    if (index < 0) return QString();
    if (m_usePdfium) {
        const QString t = m_pdfium.pageText(index);
        if (!t.isEmpty()) return t;
    }
    return m_doc.pageText(index);
}

void PdfTab::loadTextLayerForCurrentPage()
{
    if (!m_view) return;
    m_fallbackPageText.clear();
    if (m_usePdfium) {
        const QVector<PdfTextChar> chars = m_pdfium.pageChars(m_currentPage);
        m_view->setTextChars(chars);
        if (chars.isEmpty())
            m_fallbackPageText = pageTextOf(m_currentPage);
    } else {
        m_view->setTextChars(QVector<PdfTextChar>());
        m_fallbackPageText = pageTextOf(m_currentPage);
    }
    onSelectionChanged();
}

void PdfTab::copySelectedText()
{
    if (!m_view) return;
    const int n = m_view->copySelectionToClipboard();
    if (n > 0) {
        emit statusMessage(m_view->hasSelection()
                               ? TR("Copied %1 characters of selected text.").arg(n)
                               : TR("Copied the whole page text (%1 characters).").arg(n));
        return;
    }
    if (!m_fallbackPageText.isEmpty()) {
        QGuiApplication::clipboard()->setText(m_fallbackPageText);
        emit statusMessage(TR("Copied the whole page text (%1 characters).")
                               .arg(m_fallbackPageText.size()));
        return;
    }
    emit statusMessage(TR("This page has no text layer — its text is part of "
                          "an image, so there is nothing to copy."));
}

void PdfTab::selectAllText()
{
    if (!m_view) return;
    if (!m_view->hasTextLayer()) {
        emit statusMessage(TR("This page has no text layer."));
        return;
    }
    m_view->selectAllText();
    emit statusMessage(TR("Selected all %1 characters on this page.")
                           .arg(m_view->textCharCount()));
}

void PdfTab::copyPageText()
{
    QString txt = m_view ? m_view->allText() : QString();
    if (txt.isEmpty())
        txt = m_fallbackPageText.isEmpty() ? pageTextOf(m_currentPage)
                                           : m_fallbackPageText;
    if (txt.isEmpty()) {
        emit statusMessage(TR("This page has no text layer."));
        return;
    }
    QGuiApplication::clipboard()->setText(txt);
    emit statusMessage(TR("Copied the whole page text (%1 characters).")
                           .arg(txt.size()));
}

void PdfTab::copyAllText()
{
    QStringList parts;
    const int n = pageCount();
    for (int i = 0; i < n; ++i) {
        const QString t = pageTextOf(i);
        if (!t.isEmpty()) parts << t;
    }
    const QString all = parts.join(QStringLiteral("\n\n"));
    if (all.isEmpty()) {
        emit statusMessage(TR("No extractable text was found in this document."));
        return;
    }
    QGuiApplication::clipboard()->setText(all);
    emit statusMessage(TR("Copied the text of %1 page(s) (%2 characters).")
                           .arg(parts.size()).arg(all.size()));
}

void PdfTab::onSelectionChanged()
{
    const bool hasLayer = m_view && m_view->hasTextLayer();
    const bool hasAnyText = hasLayer || !m_fallbackPageText.isEmpty();
    if (m_actCopyText) m_actCopyText->setEnabled(hasAnyText);
    if (m_actSelectAllText) m_actSelectAllText->setEnabled(hasLayer);
    if (m_actCopyPageText) m_actCopyPageText->setEnabled(hasAnyText);
}

void PdfTab::onOverlayChanged()
{
    const bool anyPending = m_view && m_view->hasAnyAnnotations();
    if (anyPending && !m_modified) markModified(true);
    if (m_actUndo) m_actUndo->setEnabled(m_view && m_view->canUndo());
    if (m_actRedo) m_actRedo->setEnabled(m_view && m_view->canRedo());
    if (m_view) m_view->update();
}

void PdfTab::onViewContextMenu(const QPoint &pos)
{
    if (!m_view) return;
    QMenu menu(this);
    const bool hasSel = m_view->hasSelection();
    const bool hasLayer = m_view->hasTextLayer();
    const bool hasAnyText = hasLayer || !m_fallbackPageText.isEmpty();

    QAction *copySel = menu.addAction(TR("Copy"), this, &PdfTab::copySelectedText);
    copySel->setShortcut(QKeySequence::Copy);
    copySel->setEnabled(hasSel || hasAnyText);
    QAction *selAll = menu.addAction(TR("Select All Text"), this, &PdfTab::selectAllText);
    selAll->setShortcut(QKeySequence::SelectAll);
    selAll->setEnabled(hasLayer);
    menu.addSeparator();
    menu.addAction(TR("Copy Page Text"), this, &PdfTab::copyPageText)->setEnabled(hasAnyText);
    menu.addAction(TR("Copy All Text"), this, &PdfTab::copyAllText);
    menu.exec(m_view->mapToGlobal(pos));
}

void PdfTab::retranslate()
{
    for (auto it = m_actionSources.cbegin(); it != m_actionSources.cend(); ++it) {
        QAction *a = it.key();
        if (!a) continue;
        const QString txt = I18n::instance()->tr(QString::fromUtf8(it.value()));
        a->setToolTip(txt);
        if (!m_tooltipOnly.contains(a)) a->setText(txt);
    }
    for (auto it = m_sideBtnSources.cbegin(); it != m_sideBtnSources.cend(); ++it) {
        QPushButton *btn = it.key();
        if (!btn) continue;
        const QString txt = I18n::instance()->tr(QString::fromUtf8(it.value()));
        btn->setText(txt);
        btn->setToolTip(txt);
    }
    if (m_annotGroup) m_annotGroup->setTitle(TR("Annotate"));
    if (m_pagesGroup) m_pagesGroup->setTitle(TR("Pages"));
    if (m_moreGroup)  m_moreGroup->setTitle(TR("More"));
    if (m_pageSpin) m_pageSpin->setToolTip(TR("Go to page"));
    updateNavState();
    updatePageInfoLabel();
}

QString PdfTab::fileName() const
{
    return m_filePath.isEmpty() ? TR("untitled.pdf")
                                : QFileInfo(m_filePath).fileName();
}

bool PdfTab::loadFile(const QString &path)
{
    invalidatePageCache();
    m_usePdfium = m_pdfium.open(path);
    m_openPassword.clear();
    if (!m_usePdfium && m_pdfium.needsPassword()) {
        for (int attempt = 0; attempt < 3 && !m_usePdfium; ++attempt) {
            bool ok = false;
            const QString pw = QInputDialog::getText(
                this, TR("Password Required"),
                attempt == 0
                    ? TR("This PDF is password-protected.\nEnter the password to open it:")
                    : TR("Wrong password. Please try again:"),
                QLineEdit::Password, QString(), &ok);
            if (!ok) break;
            if (pw.isEmpty()) continue;
            if (m_pdfium.open(path, pw)) {
                m_usePdfium = true;
                m_openPassword = pw;
            }
        }
        if (!m_usePdfium) {
            emit statusMessage(TR("This PDF is password-protected."));
            return false;
        }
    }

    // When PDFium opened the file we DO NOT run the built-in PdfDocument
    // parser at all on open. That parser does a full byte-scan of the whole
    // file plus decoding of every object stream, which for a 500+ page PDF
    // both froze the UI thread (even when deferred) and held the entire
    // object graph in memory (the big RAM gap vs. SumatraPDF). PDFium already
    // provides page count / size / rendering / text / bookmarks, so the
    // built-in model is now parsed strictly ON DEMAND the first time an
    // editing/structural operation actually needs it (see ensureCoreLoaded()).
    // When PDFium is NOT available we must parse immediately — it is then the
    // only backend.
    m_coreLoaded = false;
    if (!m_usePdfium) {
        const bool coreOk = m_doc.load(path);
        m_coreLoaded = true;
        m_readOnlyEncrypted = (!m_openPassword.isEmpty() && !coreOk);
        if (!coreOk) {
            emit statusMessage(TR("Failed to open PDF: %1").arg(m_doc.error()));
            return false;
        }
    }

    m_filePath = path;
    m_currentPage = 0;
    rebuildThumbnails();
    showPage(0);     // first page paints immediately via PDFium
    populateOutline();   // bookmarks come from PDFium — cheap, no full parse
    markModified(false);
    emit statusMessage(TR("Opened %1 (%2 pages)")
                           .arg(QFileInfo(path).fileName()).arg(pageCount()));
    return true;
}

// Parse the built-in PdfDocument model lazily, exactly once, the first time a
// structural/editing feature needs it (merge/split/rotate/annotate/save/...).
// Opening + viewing a PDF through PDFium never triggers this, which is what
// keeps opening a huge document fast and light.
void PdfTab::ensureCoreLoaded()
{
    if (m_coreLoaded) return;
    m_coreLoaded = true;
    if (!m_filePath.isEmpty())
        m_doc.load(m_filePath);
}

// Fill the left-hand outline/bookmarks tree from the document's /Outlines.
// The tree is collapsed by default (the user expands branches themselves).
// Entries whose destination page could not be resolved still show (as plain
// headings) so the structure stays intact.
void PdfTab::populateOutline()
{
    if (!m_outline) return;
    m_outline->clear();

    // Prefer PDFium's bookmark reader (cheap, no full parse). Fall back to the
    // built-in model's outline only when PDFium is unavailable.
    QVector<PdfOutlineItem> items;
    if (m_usePdfium)
        items = m_pdfium.outline();
    else
        items = m_doc.outline();
    if (items.isEmpty()) {
        // No bookmarks in this PDF — hide the panel so the viewer area is wide.
        m_outline->setVisible(false);
        return;
    }
    m_outline->setVisible(true);

    std::function<void(QTreeWidgetItem *, const QVector<PdfOutlineItem> &)> add =
        [&](QTreeWidgetItem *parent, const QVector<PdfOutlineItem> &kids) {
        for (const PdfOutlineItem &oi : kids) {
            auto *node = parent ? new QTreeWidgetItem(parent)
                                : new QTreeWidgetItem(m_outline);
            node->setText(0, oi.title.isEmpty() ? QStringLiteral("…") : oi.title);
            node->setData(0, Qt::UserRole, oi.page);
            if (oi.page >= 0)
                node->setToolTip(0, TR("Page %1").arg(oi.page + 1));
            if (!oi.children.isEmpty())
                add(node, oi.children);
        }
    };
    add(nullptr, items);
    m_outline->collapseAll();   // start collapsed; user expands as needed
}

void PdfTab::invalidatePageCache()
{
    m_pageCache = QImage();
    m_pageCacheIndex = -1;
    m_pageCacheSize = QSize();
}

QSizeF PdfTab::pageSizePts(int index) const
{
    if (m_usePdfium) {
        const QSizeF s = m_pdfium.pageSizePts(index);
        if (s.isValid() && !s.isEmpty()) return s;
    }
    const PdfPageInfo pi = m_doc.pageInfo(index);
    return QSizeF(pi.width, pi.height);
}

QImage PdfTab::renderPage(int index, const QSize &targetPx) const
{
    if (index < 0) return QImage();
    // Render at PHYSICAL device pixels: multiply the logical target size by the
    // window's devicePixelRatio so PDFium rasterises at the real screen
    // resolution. The view then blits the result 1:1 (see setPage/paintEvent),
    // which is what makes the text as crisp as SumatraPDF / Word instead of
    // being resampled down from a 72-dpi×zoom bitmap.
    const qreal dpr = qMax(1.0, devicePixelRatioF());
    const QSize devPx(qMax(1, int(targetPx.width()  * dpr + 0.5)),
                      qMax(1, int(targetPx.height() * dpr + 0.5)));

    if (m_pageCacheIndex == index && m_pageCacheSize == devPx
        && !m_pageCache.isNull())
        return m_pageCache;
    QImage img;
    if (m_usePdfium && devPx.isValid() && !devPx.isEmpty())
        img = m_pdfium.renderPageToFit(index, devPx);
    if (img.isNull()) {
        QByteArray fmt;
        const QByteArray bytes = m_doc.pageSingleImage(index, fmt);
        if (!bytes.isEmpty()) img.loadFromData(bytes, fmt.constData());
    }
    if (!img.isNull()) {
        m_pageCache = img; m_pageCacheIndex = index; m_pageCacheSize = devPx;
    }
    return img;
}

int PdfTab::pageCount() const
{
    return m_usePdfium ? m_pdfium.pageCount() : m_doc.pageCount();
}

// Build a single thumbnail image for one page (rendered backend -> single
// image -> blank placeholder, in that order). Factored out so both the eager
// first-batch pass and the lazy deferred pass share the exact same logic.
static QImage makeOneThumb(PdfiumRenderer *pdfium, bool usePdfium,
                           PdfDocument *doc, int i, const QSizeF &pts)
{
    QImage thumb;
    if (usePdfium) thumb = pdfium->renderPageToFit(i, QSize(120, 160));
    if (thumb.isNull()) {
        QByteArray fmt;
        const QByteArray img = doc->pageSingleImage(i, fmt);
        if (!img.isEmpty()) {
            QImage pageImg;
            if (pageImg.loadFromData(img, fmt.constData()) && !pageImg.isNull())
                thumb = pageImg.scaled(120, 160, Qt::KeepAspectRatio,
                                       Qt::SmoothTransformation);
        }
    }
    if (thumb.isNull()) {
        QSizeF box = pts.isEmpty() ? QSizeF(120, 160)
                                   : pts.scaled(QSizeF(120, 160), Qt::KeepAspectRatio);
        thumb = QImage(qMax(1, int(box.width())), qMax(1, int(box.height())),
                       QImage::Format_RGB32);
        thumb.fill(Qt::white);
    }
    return thumb;
}

void PdfTab::rebuildThumbnails()
{
    // Thumbnail strip removed — navigation is via the document scrollbar,
    // page-number box, Prev/Next and the bookmarks tree. Kept as a no-op so
    // the many existing call sites (loadFile / refreshAfterEdit / page ops)
    // need no change.
    updateNavState();
}

void PdfTab::showPage(int index)
{
    if (index < 0 || index >= pageCount()) return;
    const bool pageChanged = (index != m_currentPage);
    m_currentPage = index;
    if (pageChanged) invalidatePageCache();

    const QSizeF pts = pageSizePts(index);
    const PdfPageInfo pi = m_doc.pageInfo(index);
    const int rotation = m_usePdfium ? 0 : pi.rotation;

    const int pxW = qMax(1, int(pts.width()  * m_zoom + 0.5));
    const int pxH = qMax(1, int(pts.height() * m_zoom + 0.5));
    const QImage bg = renderPage(index, QSize(pxW, pxH));

    m_view->setPage(index, pts.width(), pts.height(), rotation, bg);
    m_view->setScale(m_zoom);

    // Defer the (potentially slow) text-layer extraction so switching pages —
    // especially jumping via a bookmark in a 500+ page PDF — paints the page
    // immediately and only pulls the selectable-text characters a beat later.
    // If the user switches again before the timer fires, the stale request is
    // harmlessly superseded because it re-reads m_currentPage.
    QTimer::singleShot(0, this, [this, index]() {
        if (m_currentPage == index)
            loadTextLayerForCurrentPage();
    });

    updateNavState();
    updatePageInfoLabel();
    onOverlayChanged();
}

void PdfTab::updatePageInfoLabel()
{
    if (!m_info) return;
    const int n = pageCount();
    if (n <= 0) { m_info->clear(); return; }
    const QSizeF pts = pageSizePts(m_currentPage);
    const PdfPageInfo pi = m_doc.pageInfo(m_currentPage);
    const QString orient = (pts.width() > pts.height()) ? TR("landscape") : TR("portrait");
    QString text = TR("Page %1 / %2   —   %3 × %4 pt (%5)   —   rotation %6°   —   zoom %7%")
            .arg(m_currentPage + 1).arg(n)
            .arg(int(pts.width())).arg(int(pts.height()))
            .arg(orient).arg(pi.rotation).arg(qRound(m_zoom * 100));
    m_info->setText(text);
}

void PdfTab::updateNavState()
{
    const int n = pageCount();
    const bool has = n > 0;
    if (m_actFirst) m_actFirst->setEnabled(has && m_currentPage > 0);
    if (m_actPrev)  m_actPrev->setEnabled(has && m_currentPage > 0);
    if (m_actNext)  m_actNext->setEnabled(has && m_currentPage < n - 1);
    if (m_actLast)  m_actLast->setEnabled(has && m_currentPage < n - 1);
    if (m_actZoomOut) m_actZoomOut->setEnabled(m_zoom > 0.1001);
    if (m_actZoomIn)  m_actZoomIn->setEnabled(m_zoom < 7.999);
    if (m_pageSpin) {
        QSignalBlocker b(m_pageSpin);
        m_pageSpin->setRange(1, qMax(1, n));
        m_pageSpin->setValue(qBound(1, m_currentPage + 1, qMax(1, n)));
        m_pageSpin->setEnabled(has);
    }
    if (m_pageTotal) m_pageTotal->setText(QStringLiteral(" / %1 ").arg(n));
    if (m_zoomLabel) m_zoomLabel->setText(QStringLiteral(" %1% ").arg(qRound(m_zoom * 100)));
}

void PdfTab::onPageSelected(int row)
{
    // Legacy thumbnail-row handler; the strip is gone but the slot is kept
    // (harmless) in case any queued signal still references it.
    if (row < 0 || row == m_currentPage) return;
    showPage(row);
}

void PdfTab::onPageSpinChanged(int value)
{
    const int idx = value - 1;
    if (idx < 0 || idx >= pageCount() || idx == m_currentPage) return;
    showPage(idx);
}

void PdfTab::prevPage()
{ if (m_currentPage <= 0) return; showPage(m_currentPage - 1);
  if (m_scroll) m_scroll->verticalScrollBar()->setValue(0); }
void PdfTab::nextPage()
{ if (m_currentPage >= pageCount() - 1) return; showPage(m_currentPage + 1);
  if (m_scroll) m_scroll->verticalScrollBar()->setValue(0); }
void PdfTab::firstPage()
{ if (pageCount() <= 0 || m_currentPage == 0) return; showPage(0);
  if (m_scroll) m_scroll->verticalScrollBar()->setValue(0); }
void PdfTab::lastPage()
{ const int last = pageCount() - 1; if (last < 0 || m_currentPage == last) return;
  showPage(last); if (m_scroll) m_scroll->verticalScrollBar()->setValue(0); }

void PdfTab::markModified(bool on)
{
    if (m_modified == on) return;
    m_modified = on;
    emit modificationChanged(on);
}

void PdfTab::annotUndo() { if (m_view) m_view->undo(); onOverlayChanged(); }
void PdfTab::annotRedo() { if (m_view) m_view->redo(); onOverlayChanged(); }

void PdfTab::bakeAllPendingAnnotations()
{
    if (!m_view || !m_view->hasAnyAnnotations()) return;
    ensureCoreLoaded();   // baking edits the real document

    const QList<int> pages = m_view->pagesWithAnnotations();
    for (int pageIdx : pages) {
        if (pageIdx < 0 || pageIdx >= m_doc.pageCount()) continue;
        const QVector<PdfPageView::Annotation> items = m_view->annotationsOfPage(pageIdx);

        // --- Per-page rotation handling (WYSIWYG) -----------------------
        // Every page has its own /Rotate (0 / 90 / 180 / 270), independent
        // of whether the MediaBox is portrait or landscape. PDFium hands
        // us pageSizePts() in DISPLAY orientation (i.e. after /Rotate has
        // been applied), and the overlay stores annotations in that same
        // display frame. The PDF content stream is drawn in the page's
        // NATIVE MediaBox coord system (y-up), and the viewer applies
        // /Rotate at render time.
        //
        // To make baked annotations land at EXACTLY the display spot the
        // user chose (same position, same size, no extra rotation), we
        // prepend a `cm` matrix to each content fragment that maps
        // display-space coords into native-content-space coords. Because
        // `appendPageContent` wraps every fragment in q ... Q, the matrix
        // is scoped to just our fragment.
        //
        // Derivation of the matrix (page viewer rotates CW by r°):
        //   r=0:   identity
        //   r=90:  a=0  b=1  c=-1 d=0  e=mbW f=0
        //   r=180: a=-1 b=0  c=0  d=-1 e=mbW f=mbH
        //   r=270: a=0  b=-1 c=1  d=0  e=0   f=mbH
        // (See the derivation in the git log for this change.)
        const PdfPageInfo pi = m_doc.pageInfo(pageIdx);
        const int rot = ((pi.rotation % 360) + 360) % 360;
        const double mbW = pi.width;
        const double mbH = pi.height;

        auto num = [](double v) { return QByteArray::number(v, 'f', 3); };
        auto displayToContentCm = [&]() -> QByteArray {
            switch (rot) {
            case 90:  return "0 1 -1 0 " + num(mbW) + " 0 cm\n";
            case 180: return "-1 0 0 -1 " + num(mbW) + " " + num(mbH) + " cm\n";
            case 270: return "0 -1 1 0 0 " + num(mbH) + " cm\n";
            default:  return QByteArray();  // identity — no cm needed
            }
        };
        // For stampQImage we can't inject a cm inside its own q...Q block,
        // so we instead give it the content-space CENTRE of the display
        // rect plus a CCW rotation of `rot` degrees. stampQImage already
        // builds a matrix around the stamp's centre, so passing the
        // ORIGINAL (unswapped) image width/height plus rotationDeg=rot
        // makes the image land axis-aligned in display space after the
        // viewer's /Rotate pass.
        auto toContent = [=](double xd, double yd) -> QPointF {
            switch (rot) {
            case 90:  return QPointF(mbW - yd, xd);
            case 180: return QPointF(mbW - xd, mbH - yd);
            case 270: return QPointF(yd, mbH - xd);
            default:  return QPointF(xd, yd);
            }
        };
        const double stampRotCcw = double(rot);

        // A highlight must let the text / artwork underneath show through —
        // painting an opaque rectangle over it (plain `rg … re f`) hides the
        // content, which is the "highlight covers the text" bug. Real PDF
        // highlights composite with the Multiply blend mode so the yellow
        // darkens the page but keeps the glyphs visible. We therefore register
        // one shared ExtGState with /BM /Multiply and wrap every highlight
        // fill in it.
        bool needsMultiplyGs = false;
        for (const auto &a : items)
            if (a.tool == PdfPageView::Highlight) { needsMultiplyGs = true; break; }
        if (needsMultiplyGs) {
            PdfObject gs = PdfObject::makeDict();
            gs.dict["Type"] = PdfObject::makeName("ExtGState");
            gs.dict["BM"] = PdfObject::makeName("Multiply");
            // Slightly translucent as well, so even viewers that ignore the
            // blend mode still show the text through a light wash.
            gs.dict["ca"] = PdfObject::makeReal(0.45);
            const int gsNum = m_doc.addObjectPublic(gs);
            QMap<QByteArray, PdfObject> extra;
            PdfObject gsDict = PdfObject::makeDict();
            gsDict.dict["GShl"] = PdfObject::makeRef(gsNum);
            extra["ExtGState"] = gsDict;
            // Register the resource on the page now (empty content fragment so
            // nothing is drawn yet); the actual fills reference /GShl below.
            m_doc.appendPageContent(pageIdx, QByteArray(), extra);
        }

        QByteArray frag;
        if (rot != 0) frag += displayToContentCm();
        for (const auto &a : items) {
            double r = a.color.redF(), g = a.color.greenF(), b = a.color.blueF();
            switch (a.tool) {
            case PdfPageView::Highlight: {
                QRectF rc = a.rect.normalized();
                // `/GShl gs` selects the Multiply blend state so the fill
                // composites with (instead of covering) the text underneath.
                frag += "q\n/GShl gs\n" + num(r) + " " + num(g) + " " + num(b) + " rg\n"
                     + num(rc.left()) + " " + num(rc.top()) + " "
                     + num(rc.width()) + " " + num(rc.height()) + " re f\nQ\n";
                break;
            }
            case PdfPageView::Underline:
            case PdfPageView::Strike: {
                QRectF rc = a.rect.normalized();
                double y = (a.tool == PdfPageView::Underline) ? rc.bottom()
                                                              : rc.center().y();
                frag += "q\n1.5 w\n" + num(r) + " " + num(g) + " " + num(b) + " RG\n"
                     + num(rc.left()) + " " + num(y) + " m "
                     + num(rc.right()) + " " + num(y) + " l S\nQ\n";
                break;
            }
            case PdfPageView::Pen: {
                if (a.points.size() < 2) break;
                frag += "q\n2 w\n" + num(r) + " " + num(g) + " " + num(b) + " RG\n1 J 1 j\n";
                for (int i = 0; i < a.points.size(); ++i)
                    frag += num(a.points[i].x()) + " " + num(a.points[i].y())
                            + (i == 0 ? " m\n" : " l\n");
                frag += "S\nQ\n";
                break;
            }
            default: break;
            }
        }
        if (!frag.isEmpty()) m_doc.appendPageContent(pageIdx, frag);

        for (const auto &a : items) {
            switch (a.tool) {
            case PdfPageView::TextBox: {
                // In PDF display-space coordinates y-axis points up, so
                // for the normalized rect in a.rect:
                //   rc.top()    = min y = visual BOTTOM edge of the box
                //   rc.bottom() = max y = visual TOP edge of the box
                // We prepend the display→content `cm` so this rect still
                // uses display coords, same as the border strokes above.
                QRectF rc = a.rect.normalized();
                if (rc.width() < 2 || rc.height() < 2) break;
                const double lineW = qMax(0.1, m_textBoxLineWidth);
                QByteArray boxFrag;
                if (rot != 0) boxFrag += displayToContentCm();
                boxFrag += "q\n" + num(lineW) + " w\n"
                        + num(a.color.redF()) + " " + num(a.color.greenF()) + " "
                        + num(a.color.blueF()) + " RG\n"
                        + num(rc.left()) + " " + num(rc.top()) + " "
                        + num(rc.width()) + " " + num(rc.height()) + " re S\nQ\n";
                m_doc.appendPageContent(pageIdx, boxFrag);
                QFont f = pickCJKFont(11.0);
                const double pad = 3.0;
                const double k = 2.5;
                QImage txt = renderTextToImage(a.text, f, QColor(0, 0, 0),
                                               rc.width() - 2 * pad,
                                               Qt::AlignLeft | Qt::TextWordWrap);
                if (!txt.isNull()) {
                    // Use the image's natural pixel aspect ratio so the
                    // glyphs aren't stretched to fill the whole box.
                    double tw = txt.width()  / k;
                    double th = txt.height() / k;
                    const double maxW = rc.width()  - 2 * pad;
                    const double maxH = rc.height() - 2 * pad;
                    if (tw > maxW && tw > 0) {
                        const double s = maxW / tw;
                        tw *= s; th *= s;
                    }
                    if (th > maxH && th > 0) {
                        const double s = maxH / th;
                        tw *= s; th *= s;
                    }
                    // Display-space bottom-left of the text image inside
                    // the box, then mapped to content-space CENTRE via
                    // toContent() so stampQImage can rotate around it.
                    const double tx_d = rc.left() + pad;
                    const double ty_d = rc.bottom() - pad - th;
                    const QPointF cc = toContent(tx_d + tw / 2.0,
                                                 ty_d + th / 2.0);
                    const double cx = cc.x() - tw / 2.0;
                    const double cy = cc.y() - th / 2.0;
                    m_doc.stampQImage(pageIdx, txt, cx, cy, tw, th,
                                      1.0, stampRotCcw);
                }
                break;
            }
            case PdfPageView::StickyNote: {
                // Sticky notes anchor to the TOP-LEFT of the drag rect
                // (= rc.bottom() in PDF y-up).
                QRectF rc = a.rect.normalized();
                const double iconW = 24;
                const double gapW = 4;
                const double bodyW = a.text.isEmpty() ? 0 : qMax(100.0, rc.width() - iconW - gapW);
                const double totalW = iconW + (bodyW > 0 ? gapW + bodyW : 0);
                QFont bf = pickCJKFont(10.0);
                QFontMetricsF bfm(bf);
                QRectF tbr = bodyW > 0
                    ? bfm.boundingRect(QRectF(0, 0, bodyW - 6, 10000),
                                       Qt::AlignLeft | Qt::TextWordWrap, a.text)
                    : QRectF();
                const double bodyH = qMax(24.0, tbr.height() + 6);
                const double totalH = qMax(24.0, bodyH);

                const double k = 2.5;
                QImage img(int(totalW * k), int(totalH * k),
                           QImage::Format_ARGB32_Premultiplied);
                img.fill(Qt::transparent);
                QPainter p(&img);
                p.setRenderHint(QPainter::Antialiasing, true);
                p.setRenderHint(QPainter::TextAntialiasing, true);
                QRectF iconR(0, 0, iconW * k, 24 * k);
                p.setBrush(QColor(255, 220, 90));
                p.setPen(QPen(QColor(180, 150, 0), 1 * k));
                p.drawRect(iconR);
                QFont ifont = pickCJKFont(14 * k);
                p.setFont(ifont);
                p.setPen(QColor(90, 70, 0));
                p.drawText(iconR, Qt::AlignCenter, QStringLiteral("✎"));
                if (bodyW > 0) {
                    QRectF bodyR(iconR.right() + gapW * k, 0, bodyW * k, bodyH * k);
                    p.setBrush(QColor(255, 245, 190, 235));
                    p.setPen(QPen(QColor(200, 170, 40), 1 * k));
                    p.drawRect(bodyR);
                    p.setPen(QColor(50, 40, 0));
                    QFont tf = pickCJKFont(10 * k);
                    p.setFont(tf);
                    p.drawText(bodyR.adjusted(3 * k, 2 * k, -3 * k, -2 * k),
                               Qt::AlignLeft | Qt::TextWordWrap, a.text);
                }
                p.end();

                // Display-space bottom-left of the sticky-note image,
                // then map to content-space CENTRE for stampQImage.
                const double xd = rc.left();
                const double yd = rc.bottom() - totalH;
                const QPointF cc = toContent(xd + totalW / 2.0,
                                             yd + totalH / 2.0);
                m_doc.stampQImage(pageIdx, img,
                                  cc.x() - totalW / 2.0,
                                  cc.y() - totalH / 2.0,
                                  totalW, totalH, 1.0, stampRotCcw);
                break;
            }
            case PdfPageView::Stamp: {
                // The overlay's rect uses rc.top() as visual BOTTOM in
                // PDF y-up. Map the display centre into content space so
                // stampQImage can rotate the image by the page's /Rotate
                // around that centre — keeping the stamp axis-aligned in
                // display after the viewer's /Rotate pass.
                if (a.image.isNull()) break;
                QRectF rc = a.rect.normalized();
                if (rc.width() < 2 || rc.height() < 2) break;
                const QPointF cc = toContent(rc.center().x(), rc.center().y());
                const double w = rc.width();
                const double h = rc.height();
                m_doc.stampQImage(pageIdx, a.image,
                                  cc.x() - w / 2.0,
                                  cc.y() - h / 2.0,
                                  w, h, 1.0, stampRotCcw);
                break;
            }
            default: break;
            }
        }
    }

    m_view->clearAllAnnotations();
    onOverlayChanged();
    markModified(true);
}

void PdfTab::refreshAfterEdit()
{
    invalidatePageCache();

    if (PdfiumRenderer::isAvailable()) {
        const QByteArray bytes = m_doc.serialize();
        if (!bytes.isEmpty()) {
            if (m_renderTempPath.isEmpty()) {
                m_renderTempPath = QDir::temp().filePath(
                    QStringLiteral("terminalpp_pdf_%1.pdf")
                        .arg(quintptr(this), 0, 16));
            }
            QFile f(m_renderTempPath);
            if (f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
                f.write(bytes);
                f.close();
                if (m_pdfium.open(m_renderTempPath))
                    m_usePdfium = true;
            }
        }
    }

    if (m_currentPage >= pageCount())
        m_currentPage = qMax(0, pageCount() - 1);
    rebuildThumbnails();
    showPage(m_currentPage);
}

QByteArray PdfTab::currentPdfBytes() const
{
    const_cast<PdfTab *>(this)->ensureCoreLoaded();
    return m_doc.serialize();
}

void PdfTab::reloadFromBytes(const QByteArray &data)
{
    PdfDocument nd;
    if (nd.loadData(data)) {
        m_doc = nd;
        if (m_currentPage >= m_doc.pageCount())
            m_currentPage = qMax(0, m_doc.pageCount() - 1);
        refreshAfterEdit();
    }
}

void PdfTab::saveFromToolbar()
{
    if (m_filePath.isEmpty()) {
        const QString path = QFileDialog::getSaveFileName(
            this, TR("Save As"), QString(), TR("PDF Files (*.pdf)"));
        if (path.isEmpty()) return;
        saveAs(path);
        return;
    }
    save();
}

bool PdfTab::save()
{
    if (m_filePath.isEmpty()) return false;
    ensureCoreLoaded();
    bakeAllPendingAnnotations();
    QByteArray data = m_doc.serialize();
    QFile f(m_filePath);
    if (!f.open(QIODevice::WriteOnly)) {
        emit statusMessage(TR("Cannot write %1").arg(m_filePath));
        return false;
    }
    f.write(data); f.close();
    markModified(false);
    emit statusMessage(TR("Saved %1").arg(m_filePath));
    refreshAfterEdit();
    return true;
}

bool PdfTab::saveAs(const QString &path)
{
    ensureCoreLoaded();
    bakeAllPendingAnnotations();
    QByteArray data = m_doc.serialize();
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly)) return false;
    f.write(data); f.close();
    m_filePath = path;
    markModified(false);
    emit statusMessage(TR("Saved %1").arg(path));
    refreshAfterEdit();
    return true;
}

void PdfTab::applyTheme(const EditorTheme &) {}

QVector<QImage> PdfTab::printablePages()
{
    QVector<QImage> out;
    const int count = pageCount();
    out.reserve(count);
    for (int i = 0; i < count; ++i) {
        if (m_usePdfium) {
            const QImage img = m_pdfium.renderPage(i, 150.0);
            if (!img.isNull()) { out.append(img); continue; }
        }
        QByteArray fmt;
        const QByteArray data = m_doc.pageSingleImage(i, fmt);
        if (!data.isEmpty()) {
            QImage img;
            if (img.loadFromData(data, fmt.constData()) && !img.isNull()) {
                out.append(img); continue;
            }
        }
        const PdfPageInfo pi = m_doc.pageInfo(i);
        const int w = qMax(1, int(pi.width  * 150.0 / 72.0));
        const int h = qMax(1, int(pi.height * 150.0 / 72.0));
        QImage page(w, h, QImage::Format_RGB32);
        page.fill(Qt::white);
        const QString text = m_doc.pageText(i);
        if (!text.isEmpty()) {
            QPainter p(&page);
            p.setPen(Qt::black);
            QFont f = pickCJKFont(11.0);
            p.setFont(f);
            const int margin = 75;
            p.drawText(QRect(margin, margin, w - 2 * margin, h - 2 * margin),
                       Qt::AlignLeft | Qt::AlignTop | Qt::TextWordWrap, text);
        }
        out.append(page);
    }
    return out;
}

void PdfTab::setZoom(double z)
{
    const double old = m_zoom;
    m_zoom = qBound(0.10, z, 8.0);
    if (m_view) m_view->setScale(m_zoom);
    if (!qFuzzyCompare(old, m_zoom) && pageCount() > 0) {
        invalidatePageCache();
        const QSizeF pts = pageSizePts(m_currentPage);
        const int pxW = qMax(1, int(pts.width()  * m_zoom + 0.5));
        const int pxH = qMax(1, int(pts.height() * m_zoom + 0.5));
        const QImage bg = renderPage(m_currentPage, QSize(pxW, pxH));
        if (!bg.isNull() && m_view) {
            const PdfPageInfo pi = m_doc.pageInfo(m_currentPage);
            m_view->setPage(m_currentPage, pts.width(), pts.height(),
                            m_usePdfium ? 0 : pi.rotation, bg);
            m_view->setScale(m_zoom);
            loadTextLayerForCurrentPage();
        }
    }
    updateNavState();
    updatePageInfoLabel();
}
void PdfTab::zoomIn()    { setZoom(m_zoom * 1.25); }
void PdfTab::zoomOut()   { setZoom(m_zoom / 1.25); }
void PdfTab::zoomReset() { setZoom(1.0); }

void PdfTab::fitWidth()
{
    if (!m_view || !m_scroll || pageCount() <= 0) return;
    const double pw = m_view->displayWidthPts();
    if (pw <= 0) return;
    const int sb = m_scroll->verticalScrollBar()
                       ? m_scroll->verticalScrollBar()->sizeHint().width() : 16;
    const double avail = qMax(80, m_scroll->viewport()->width() - sb - 48);
    setZoom(avail / pw);
}
void PdfTab::fitPage()
{
    if (!m_view || !m_scroll || pageCount() <= 0) return;
    const double pw = m_view->displayWidthPts();
    const double ph = m_view->displayHeightPts();
    if (pw <= 0 || ph <= 0) return;
    const double availW = qMax(80, m_scroll->viewport()->width() - 48);
    const double availH = qMax(80, m_scroll->viewport()->height() - 48);
    setZoom(qMin(availW / pw, availH / ph));
}

void PdfTab::setToolSelect()    { if (m_view) m_view->setTool(PdfPageView::Select); }
void PdfTab::setToolHighlight() { m_view->setTool(PdfPageView::Highlight);  m_view->setColor(m_annotColor); }
void PdfTab::setToolUnderline() { m_view->setTool(PdfPageView::Underline);  m_view->setColor(m_annotColor); }
void PdfTab::setToolStrike()    { m_view->setTool(PdfPageView::Strike);     m_view->setColor(m_annotColor); }
void PdfTab::setToolTextBox()   { m_view->setTool(PdfPageView::TextBox);    m_view->setColor(m_annotColor); }
void PdfTab::setToolStickyNote(){ m_view->setTool(PdfPageView::StickyNote); m_view->setColor(m_annotColor); }
void PdfTab::setToolPen()       { m_view->setTool(PdfPageView::Pen);        m_view->setColor(m_annotColor); }

void PdfTab::setToolStamp()
{
    if (!m_view) return;
    QString f = QFileDialog::getOpenFileName(
        this, TR("Choose stamp image"), QString(),
        TR("Images (*.png *.jpg *.jpeg *.bmp *.gif)"));
    if (f.isEmpty()) { setToolSelect(); return; }
    QImage img(f);
    if (img.isNull()) {
        QFile fd(f);
        if (fd.open(QIODevice::ReadOnly)) img.loadFromData(fd.readAll());
    }
    if (img.isNull()) {
        QMessageBox::warning(this, TR("Stamp"), TR("Could not load the image."));
        setToolSelect();
        return;
    }
    m_view->setStampImage(img);
    m_view->setTool(PdfPageView::Stamp);
    emit statusMessage(TR("Stamp tool: drag a rectangle on the page to place the image."));
}

void PdfTab::pickAnnotColor()
{
    QColor c = QColorDialog::getColor(m_annotColor, this, TR("Annotation Color"));
    if (c.isValid()) { m_annotColor = c; m_view->setColor(c); }
}

void PdfTab::pickTextBoxLineWidth()
{
    // Ask the user for the Text Box border thickness in PDF points. The value
    // is persisted on the tab and applied to every Text Box baked on Save.
    bool ok = false;
    const double w = QInputDialog::getDouble(
        this, TR("Text Box Line Width"),
        TR("Border thickness (points, 0 = none):"),
        m_textBoxLineWidth, 0.0, 20.0, 2, &ok);
    if (!ok) return;
    m_textBoxLineWidth = qMax(0.0, w);
    emit statusMessage(TR("Text box border set to %1 pt.")
                           .arg(QString::number(m_textBoxLineWidth, 'f', 2)));
}

void PdfTab::mergePdf()
{
    QStringList files = QFileDialog::getOpenFileNames(
        this, TR("Select PDF(s) to append"), QString(), TR("PDF Files (*.pdf)"));
    if (files.isEmpty()) return;
    ensureCoreLoaded();
    for (const QString &f : files) {
        PdfDocument other;
        if (other.load(f)) m_doc.appendDocument(other);
    }
    refreshAfterEdit();
    markModified(true);
    emit statusMessage(TR("Merged %1 file(s).").arg(files.size()));
}

bool PdfTab::writeAndOpenDerived(const PdfDocument &part, const QString &suggestedPath)
{
    QFile f(suggestedPath);
    if (!f.open(QIODevice::WriteOnly)) {
        emit statusMessage(TR("Cannot write %1").arg(suggestedPath));
        return false;
    }
    f.write(part.serialize()); f.close();
    emit openPdfRequested(suggestedPath);
    return true;
}

void PdfTab::splitPdf()
{
    ensureCoreLoaded();
    if (m_doc.pageCount() < 2) {
        QMessageBox::information(this, TR("Split"), TR("Nothing to split."));
        return;
    }
    bool ok = false;
    int at = QInputDialog::getInt(this, TR("Split PDF"),
                                  TR("Split AFTER page number:"), 1, 1,
                                  m_doc.pageCount() - 1, 1, &ok);
    if (!ok) return;

    QString base = QFileInfo(m_filePath.isEmpty() ? "document.pdf" : m_filePath)
                       .completeBaseName();
    QString dir  = m_filePath.isEmpty() ? QDir::homePath()
                                        : QFileInfo(m_filePath).absolutePath();
    const int total = m_doc.pageCount();
    QString out1Default = QDir(dir).filePath(
        QStringLiteral("%1_pages_1-%2.pdf").arg(base).arg(at));
    QString out2Default = QDir(dir).filePath(
        QStringLiteral("%1_pages_%2-%3.pdf").arg(base).arg(at + 1).arg(total));

    QString out1 = QFileDialog::getSaveFileName(this,
        TR("Save first part"), out1Default, TR("PDF Files (*.pdf)"));
    if (out1.isEmpty()) return;
    QString out2 = QFileDialog::getSaveFileName(this,
        TR("Save second part"), out2Default, TR("PDF Files (*.pdf)"));
    if (out2.isEmpty()) return;

    QList<int> first, second;
    for (int i = 0; i < at; ++i) first.append(i);
    for (int i = at; i < total; ++i) second.append(i);

    PdfDocument p1 = m_doc.extractPages(first);
    PdfDocument p2 = m_doc.extractPages(second);
    const bool ok1 = writeAndOpenDerived(p1, out1);
    const bool ok2 = writeAndOpenDerived(p2, out2);
    if (ok1 && ok2)
        emit statusMessage(TR("Split into 2 files and opened them in new tabs."));
}

void PdfTab::deleteCurrentPage()
{
    ensureCoreLoaded();
    if (m_doc.pageCount() <= 1) {
        QMessageBox::information(this, TR("Delete Page"),
                                 TR("A PDF must have at least one page."));
        return;
    }
    m_doc.deletePage(m_currentPage);
    if (m_currentPage >= m_doc.pageCount())
        m_currentPage = m_doc.pageCount() - 1;
    refreshAfterEdit();
    markModified(true);
}

void PdfTab::insertPages()
{
    QStringList files = QFileDialog::getOpenFileNames(
        this, TR("Select PDF(s) to insert"), QString(), TR("PDF Files (*.pdf)"));
    if (files.isEmpty()) return;
    ensureCoreLoaded();
    int at = m_currentPage;
    for (const QString &f : files) {
        PdfDocument other;
        if (other.load(f)) {
            m_doc.insertDocument(at, other);
            at += other.pageCount();
        }
    }
    refreshAfterEdit();
    markModified(true);
    emit statusMessage(TR("Inserted %1 file(s).").arg(files.size()));
}

void PdfTab::extractPages()
{
    ensureCoreLoaded();
    bool ok = false;
    QString spec = QInputDialog::getText(
        this, TR("Extract Pages"),
        TR("Pages to extract (e.g. 1-3,5,8):"), QLineEdit::Normal,
        QString("1-%1").arg(m_doc.pageCount()), &ok);
    if (!ok || spec.trimmed().isEmpty()) return;

    QList<int> idx;
    for (const QString &part : spec.split(',', Qt::SkipEmptyParts)) {
        QString p = part.trimmed();
        if (p.contains('-')) {
            QStringList ab = p.split('-');
            if (ab.size() == 2) {
                int a = ab[0].toInt(), b = ab[1].toInt();
                for (int i = a; i <= b; ++i)
                    if (i >= 1 && i <= m_doc.pageCount()) idx.append(i - 1);
            }
        } else {
            int i = p.toInt();
            if (i >= 1 && i <= m_doc.pageCount()) idx.append(i - 1);
        }
    }
    if (idx.isEmpty()) return;

    QString base = QFileInfo(m_filePath.isEmpty() ? "document.pdf" : m_filePath)
                       .completeBaseName();
    QString dir  = m_filePath.isEmpty() ? QDir::homePath()
                                        : QFileInfo(m_filePath).absolutePath();
    QString safeSpec = spec;
    safeSpec.replace(QRegularExpression("[^0-9A-Za-z_,\\-]"), "_");
    QString suggested = QDir(dir).filePath(
        QStringLiteral("%1_extract_%2.pdf").arg(base, safeSpec));

    QString out = QFileDialog::getSaveFileName(this, TR("Save extracted PDF"),
                                               suggested, TR("PDF Files (*.pdf)"));
    if (out.isEmpty()) return;
    PdfDocument part = m_doc.extractPages(idx);
    if (writeAndOpenDerived(part, out))
        emit statusMessage(TR("Extracted %1 page(s) to %2 and opened it in a new tab.")
                               .arg(idx.size()).arg(out));
}

void PdfTab::rotateCurrentLeft()  { ensureCoreLoaded(); m_doc.rotatePage(m_currentPage, -90); refreshAfterEdit(); markModified(true); }
void PdfTab::rotateCurrentRight() { ensureCoreLoaded(); m_doc.rotatePage(m_currentPage,  90); refreshAfterEdit(); markModified(true); }

void PdfTab::movePageUp()
{
    if (m_currentPage <= 0) return;
    ensureCoreLoaded();
    m_doc.movePage(m_currentPage, m_currentPage - 1);
    m_currentPage--;
    refreshAfterEdit();
    markModified(true);
}
void PdfTab::movePageDown()
{
    ensureCoreLoaded();
    if (m_currentPage >= m_doc.pageCount() - 1) return;
    m_doc.movePage(m_currentPage, m_currentPage + 1);
    m_currentPage++;
    refreshAfterEdit();
    markModified(true);
}

namespace {
class SignatureCanvas : public QWidget
{
public:
    explicit SignatureCanvas(QWidget *parent = nullptr) : QWidget(parent)
    {
        setFixedSize(500, 200);
        m_img = QImage(size(), QImage::Format_ARGB32);
        m_img.fill(Qt::transparent);
    }
    QImage image() const { return m_img; }
    void clearCanvas() { m_img.fill(Qt::transparent); update(); }
protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.fillRect(rect(), Qt::white);
        p.setPen(QColor(200, 200, 200));
        p.drawRect(rect().adjusted(0, 0, -1, -1));
        p.drawImage(0, 0, m_img);
    }
    void mousePressEvent(QMouseEvent *e) override { m_last = e->pos(); m_drawing = true; }
    void mouseMoveEvent(QMouseEvent *e) override
    {
        if (!m_drawing) return;
        QPainter p(&m_img);
        p.setPen(QPen(Qt::black, 2.5, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        p.drawLine(m_last, e->pos());
        m_last = e->pos();
        update();
    }
    void mouseReleaseEvent(QMouseEvent *) override { m_drawing = false; }
private:
    QImage m_img;
    QPoint m_last;
    bool m_drawing = false;
};
} // namespace

void PdfTab::drawSignature()
{
    if (!m_view) return;
    QDialog dlg(this);
    dlg.setWindowTitle(TR("Draw Signature"));
    auto *v = new QVBoxLayout(&dlg);
    v->addWidget(new QLabel(TR("Draw your signature below, then click OK. "
                               "You can drag / resize it on the page before saving."), &dlg));
    auto *canvas = new SignatureCanvas(&dlg);
    v->addWidget(canvas);
    auto *clearBtn = new QPushButton(TR("Clear"), &dlg);
    connect(clearBtn, &QPushButton::clicked, canvas, &SignatureCanvas::clearCanvas);
    v->addWidget(clearBtn);
    auto *bb = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
    connect(bb, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    connect(bb, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    v->addWidget(bb);
    if (dlg.exec() != QDialog::Accepted) return;

    QImage sig = canvas->image();
    if (sig.isNull()) return;

    PdfPageView::Annotation a;
    a.tool = PdfPageView::Stamp;
    a.image = sig;
    // Place the signature at the bottom-right of the DISPLAYED page (so
    // rotated landscape pages get the signature in their displayed bottom-
    // right, not in the MediaBox's bottom-right).
    const double pageW = m_view->displayWidthPts();
    const double pageH = m_view->displayHeightPts();
    const double w = 150, h = 60;
    const double margin = 40;
    const double x = qMax(margin, pageW - w - margin);
    const double y = margin;  // PDF y-up: margin above visual bottom
    // Normalised rect (positive height) so the resize handles behave
    // consistently from the first pick-up.
    a.rect = QRectF(x, y, w, h);
    m_view->insertAnnotationOnCurrentPage(a);
    emit statusMessage(TR("Signature added. Drag or resize it, then Save."));
}

void PdfTab::imageSignature()
{
    if (!m_view) return;
    QString f = QFileDialog::getOpenFileName(
        this, TR("Choose signature image"), QString(),
        TR("Images (*.png *.jpg *.jpeg *.bmp)"));
    if (f.isEmpty()) return;
    QImage img(f);
    if (img.isNull()) {
        QFile fd(f);
        if (fd.open(QIODevice::ReadOnly)) img.loadFromData(fd.readAll());
    }
    if (img.isNull()) {
        QMessageBox::warning(this, TR("Signature"), TR("Could not load the image."));
        return;
    }
    PdfPageView::Annotation a;
    a.tool = PdfPageView::Stamp;
    a.image = img;
    // Place at the bottom-right of the DISPLAYED page (rotated or not).
    const double pageW = m_view->displayWidthPts();
    const double pageH = m_view->displayHeightPts();
    double w = 160;
    double h = w * (img.height() / double(qMax(1, img.width())));
    if (h < 20) h = 20;
    const double margin = 40;
    const double x = qMax(margin, pageW - w - margin);
    const double y = margin;  // PDF y-up: margin above visual bottom
    // Normalised rect (positive height) so resize handles work correctly
    // from the first pick-up.
    a.rect = QRectF(x, y, w, h);
    m_view->insertAnnotationOnCurrentPage(a);
    emit statusMessage(TR("Image signature added. Drag or resize it, then Save."));
}

void PdfTab::exportToImages()
{
    QString dir = QFileDialog::getExistingDirectory(this, TR("Output folder"));
    if (dir.isEmpty()) return;
    QString fmt = QInputDialog::getItem(this, TR("Image Format"),
                                        TR("Export each page as:"),
                                        {"PNG", "JPG"}, 0, false);
    QString base = QFileInfo(m_filePath.isEmpty() ? "page.pdf" : m_filePath)
                       .completeBaseName();
    int saved = 0;
    const int n = pageCount();
    for (int i = 0; i < n; ++i) {
        QImage page;
        if (m_usePdfium) page = m_pdfium.renderPage(i, 150.0);
        if (page.isNull()) {
            QByteArray f;
            const QByteArray img = m_doc.pageSingleImage(i, f);
            if (!img.isEmpty()) page.loadFromData(img, f.constData());
        }
        if (page.isNull()) {
            const QSizeF pts = pageSizePts(i);
            page = QImage(qMax(1, int(pts.width()  * 150 / 72)),
                          qMax(1, int(pts.height() * 150 / 72)),
                          QImage::Format_RGB32);
            page.fill(Qt::white);
        }
        QString outPath = QString("%1/%2_%3.%4").arg(dir, base)
                              .arg(i + 1, 3, 10, QChar('0'))
                              .arg(fmt.toLower());
        if (page.save(outPath, fmt.toLatin1().constData(),
                      fmt == "JPG" ? 90 : -1))
            ++saved;
    }
    emit statusMessage(TR("Exported %1 page image(s) to %2").arg(saved).arg(dir));
}

void PdfTab::imagesToPdfReplace() { /* reserved */ }

void PdfTab::exportToWord()
{
    QString text;
    if (m_usePdfium) {
        QStringList parts;
        const int n = m_pdfium.pageCount();
        for (int i = 0; i < n; ++i) parts << m_pdfium.pageText(i);
        text = parts.join(QStringLiteral("\n\n"));
    }
    if (text.trimmed().isEmpty()) { ensureCoreLoaded(); text = m_doc.allText(); }
    if (text.trimmed().isEmpty()) {
        QMessageBox::information(this, TR("To Word"),
            TR("No extractable text was found. This PDF may be a scanned image; "
               "use \"To Images\" instead."));
        return;
    }
    QString out = QFileDialog::getSaveFileName(
        this, TR("Export to Word (RTF)"),
        m_filePath.isEmpty() ? QString()
                             : QFileInfo(m_filePath).completeBaseName() + ".rtf",
        TR("Word / RTF document (*.rtf)"));
    if (out.isEmpty()) return;
    if (!out.endsWith(".rtf", Qt::CaseInsensitive)) out += ".rtf";

    QByteArray rtf = "{\\rtf1\\ansi\\deff0{\\fonttbl{\\f0 Calibri;}}\\fs22\n";
    for (QChar ch : text) {
        ushort u = ch.unicode();
        if (ch == '\n') rtf += "\\par\n";
        else if (ch == '\\' ) rtf += "\\\\";
        else if (ch == '{') rtf += "\\{";
        else if (ch == '}') rtf += "\\}";
        else if (u < 128) rtf += char(u);
        else rtf += "\\u" + QByteArray::number((short)u) + "?";
    }
    rtf += "}";

    QFile f(out);
    if (!f.open(QIODevice::WriteOnly)) {
        QMessageBox::warning(this, TR("To Word"), TR("Cannot write %1").arg(out));
        return;
    }
    f.write(rtf); f.close();
    emit statusMessage(TR("Exported text to %1 (layout not preserved).").arg(out));
}

void PdfTab::compressPdf()
{
    ensureCoreLoaded();
    bakeAllPendingAnnotations();
    qint64 originalSize = m_filePath.isEmpty() ? 0 : QFileInfo(m_filePath).size();
    const QByteArray before = m_doc.serialize();
    if (originalSize <= 0) originalSize = before.size();

    QByteArray after = before;
    PdfDocument work;
    if (work.loadData(before)) {
        work.compressStreams();
        const QByteArray squeezed = work.serialize();
        if (!squeezed.isEmpty() && squeezed.size() < after.size())
            after = squeezed;
    }
    PdfDocument nd;
    if (nd.loadData(after) && nd.isValid()) {
        const QByteArray re = nd.serialize();
        if (!re.isEmpty() && re.size() < after.size()) after = re;
    }

    QString out = QFileDialog::getSaveFileName(
        this, TR("Save compressed PDF"),
        m_filePath.isEmpty() ? QString() : m_filePath, TR("PDF Files (*.pdf)"));
    if (out.isEmpty()) return;
    QFile f(out);
    if (!f.open(QIODevice::WriteOnly)) {
        emit statusMessage(TR("Cannot write %1").arg(out));
        return;
    }
    f.write(after); f.close();

    const qint64 writtenSize = QFileInfo(out).size();
    if (writtenSize < originalSize) {
        const double ratio = 100.0 * (originalSize - writtenSize) / originalSize;
        emit statusMessage(TR("Compressed: %1 KB → %2 KB (%3% smaller)")
                               .arg(originalSize / 1024).arg(writtenSize / 1024)
                               .arg(QString::number(ratio, 'f', 1)));
    } else {
        emit statusMessage(TR("Already fully compressed: %1 KB → %2 KB.")
                               .arg(originalSize / 1024).arg(writtenSize / 1024));
    }
}

void PdfTab::addTextWatermark()
{
    ensureCoreLoaded();
    bool ok = false;
    QString text = QInputDialog::getText(this, TR("Text Watermark"),
                                          TR("Watermark text:"), QLineEdit::Normal,
                                          TR("CONFIDENTIAL"), &ok);
    if (!ok || text.isEmpty()) return;
    double angle = -30.0;
    if (!askPdfWatermarkAngle(this, &angle)) return;

    const int total = m_doc.pageCount();
    for (int i = 0; i < total; ++i) {
        const PdfPageInfo pi = m_doc.pageInfo(i);
        // A single compact text bitmap is reused across the whole page. The
        // former implementation generated a full-page ARGB image for every
        // page, which caused a large memory spike on long PDFs.
        const double pt = qMax(18.0, pi.width / 16.0);
        QFont font = pickCJKFont(pt, true);
        QImage tile = renderTextToImage(text, font, QColor(150, 150, 150, 64),
                                        0.0, Qt::AlignLeft | Qt::AlignVCenter);
        if (tile.isNull()) continue;
        // renderTextToImage uses 2.5x supersampling; convert its pixel size
        // back to PDF points while retaining the sharper embedded glyphs.
        m_doc.stampTiledQImage(i, tile,
                                tile.width() / 2.5, tile.height() / 2.5,
                                1.0, angle);
    }
    refreshAfterEdit();
    markModified(true);
    emit statusMessage(TR("Text watermark applied to all pages."));
}

void PdfTab::addImageWatermark()
{
    QString f = QFileDialog::getOpenFileName(
        this, TR("Choose watermark image"), QString(),
        TR("Images (*.png *.jpg *.jpeg *.bmp)"));
    if (f.isEmpty()) return;
    double angle = 0.0;
    if (!askPdfWatermarkAngle(this, &angle)) return;
    ensureCoreLoaded();
    QImage wmImg(f);
    if (wmImg.isNull()) {
        QFile fd(f);
        if (fd.open(QIODevice::ReadOnly)) wmImg.loadFromData(fd.readAll());
    }
    if (wmImg.isNull()) {
        QMessageBox::warning(this, TR("Image WM"), TR("Could not load the image."));
        return;
    }
    // Centre the (optionally rotated) image watermark on every page, scaled to
    // ~40% of the page width — stampQImage rotates around the stamp centre so
    // the direction option works for images too.
    const int total = m_doc.pageCount();
    for (int i = 0; i < total; ++i) {
        const PdfPageInfo pi = m_doc.pageInfo(i);
        const double w = pi.width * 0.4;
        const double h = w * (wmImg.height() / double(qMax(1, wmImg.width())));
        const double x = (pi.width  - w) / 2.0;
        const double y = (pi.height - h) / 2.0;
        m_doc.stampQImage(i, wmImg, x, y, w, h, 0.25, angle);
    }
    refreshAfterEdit();
    markModified(true);
    emit statusMessage(TR("Image watermark applied to all pages."));
}

void PdfTab::setOpenPassword()
{
    ensureCoreLoaded();
    bool ok = false;
    QString pw = QInputDialog::getText(this, TR("Set Open Password"),
                                       TR("Password required to open the PDF:"),
                                       QLineEdit::Password, QString(), &ok);
    if (!ok || pw.isEmpty()) return;
    QString out = QFileDialog::getSaveFileName(
        this, TR("Save encrypted PDF"),
        m_filePath.isEmpty() ? QString() : m_filePath, TR("PDF Files (*.pdf)"));
    if (out.isEmpty()) return;

    bakeAllPendingAnnotations();
    PdfDocument copy;
    copy.loadData(m_doc.serialize());
    copy.encrypt(pw);
    QFile f(out);
    if (f.open(QIODevice::WriteOnly)) { f.write(copy.serialize()); f.close(); }
    emit statusMessage(TR("Encrypted PDF written to %1").arg(out));
}

void PdfTab::fillForms()
{
    ensureCoreLoaded();
    QStringList fields = m_doc.formTextFields();
    if (fields.isEmpty()) {
        QMessageBox::information(this, TR("Fill Form"),
                                 TR("No fillable text fields were found in this PDF."));
        return;
    }
    QDialog dlg(this);
    dlg.setWindowTitle(TR("Fill Form"));
    auto *form = new QFormLayout(&dlg);
    QList<QLineEdit *> edits;
    for (const QString &name : fields) {
        auto *edit = new QLineEdit(&dlg);
        form->addRow(name, edit);
        edits.append(edit);
    }
    auto *bb = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
    connect(bb, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    connect(bb, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    form->addRow(bb);
    if (dlg.exec() != QDialog::Accepted) return;

    int n = 0;
    for (int i = 0; i < fields.size(); ++i) {
        if (!edits[i]->text().isEmpty()) {
            if (m_doc.fillFormField(fields[i], edits[i]->text())) ++n;
        }
    }
    refreshAfterEdit();
    markModified(true);
    emit statusMessage(TR("Filled %1 field(s).").arg(n));
}

#include "pdftab.moc"

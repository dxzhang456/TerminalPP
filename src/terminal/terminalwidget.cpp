#include "terminalwidget.h"
#include "ansiparser.h"

#include <QPainter>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QWheelEvent>
#include <QScrollBar>
#include <QApplication>
#include <QClipboard>
#include <QFontMetricsF>
#include <QTimer>
#include <algorithm>

TerminalWidget::TerminalWidget(QWidget *parent)
    : QAbstractScrollArea(parent)
{
    m_parser = new AnsiParser(this);
    connect(m_parser, &AnsiParser::screenUpdated,
            this, &TerminalWidget::onScreenUpdated);
    m_redrawTimer = new QTimer(this);
    m_redrawTimer->setSingleShot(true);
    m_redrawTimer->setInterval(16);
    connect(m_redrawTimer, &QTimer::timeout, viewport(),
            qOverload<>(&QWidget::update));
    m_selectionScrollTimer = new QTimer(this);
    m_selectionScrollTimer->setInterval(30);
    connect(m_selectionScrollTimer, &QTimer::timeout,
            this, &TerminalWidget::autoScrollSelection);

    m_font = QFont("Consolas", 11);
    m_font.setStyleHint(QFont::Monospace);
    setTerminalFont(m_font);

    setFocusPolicy(Qt::StrongFocus);
    viewport()->setCursor(Qt::IBeamCursor);
    viewport()->setContextMenuPolicy(Qt::PreventContextMenu);
    setAttribute(Qt::WA_InputMethodEnabled, true);
    // Keep keyboard focus on the scroll area itself (not the viewport) so our
    // keyPressEvent/inputMethodEvent overrides receive all input.
    viewport()->setFocusPolicy(Qt::NoFocus);
    viewport()->setAttribute(Qt::WA_InputMethodEnabled, true);

    QPalette pal = viewport()->palette();
    pal.setColor(QPalette::Window, m_defaultBg);
    viewport()->setPalette(pal);
    viewport()->setAutoFillBackground(true);

    verticalScrollBar()->setRange(0, 0);
}

void TerminalWidget::setColors(const QColor &fg, const QColor &bg)
{
    m_defaultFg = fg;
    m_defaultBg = bg;
    QPalette pal = viewport()->palette();
    pal.setColor(QPalette::Window, m_defaultBg);
    viewport()->setPalette(pal);
    viewport()->update();
}

void TerminalWidget::setTerminalFont(const QFont &f)
{
    m_font = f;
    QFontMetricsF fm(m_font);
    m_charWidth = qMax(1, qRound(fm.horizontalAdvance(QLatin1Char('M'))));
    m_charHeight = qMax(1, qRound(fm.height()));
    recalcGrid();
    viewport()->update();
}

int TerminalWidget::termRows() const { return m_rows; }
int TerminalWidget::termCols() const { return m_cols; }

void TerminalWidget::clearScreen()
{
    m_parser->reset();
    viewport()->update();
}

void TerminalWidget::recalcGrid()
{
    int w = viewport()->width();
    int h = viewport()->height();
    int cols = qMax(1, w / m_charWidth);
    int rows = qMax(1, h / m_charHeight);
    if (cols != m_cols || rows != m_rows) {
        m_cols = cols;
        m_rows = rows;
        m_parser->setSize(m_rows, m_cols);
        emit sizeChanged(m_rows, m_cols);
    }
}

void TerminalWidget::updateScrollBar()
{
    int sb = m_parser->scrollbackSize();
    verticalScrollBar()->setRange(0, sb);
    verticalScrollBar()->setPageStep(m_rows);
    if (m_scrollOffset == 0)
        verticalScrollBar()->setValue(sb);
}

void TerminalWidget::onScreenUpdated()
{
    updateScrollBar();
    if (!m_redrawTimer->isActive())
        m_redrawTimer->start();
}

void TerminalWidget::resizeEvent(QResizeEvent *event)
{
    QAbstractScrollArea::resizeEvent(event);
    recalcGrid();
    updateScrollBar();
}

void TerminalWidget::paintEvent(QPaintEvent *)
{
    QPainter p(viewport());
    p.setFont(m_font);
    p.fillRect(viewport()->rect(), m_defaultBg);

    const QVector<QVector<TermCell>> &screen = m_parser->screen();
    const QVector<QVector<TermCell>> &sb = m_parser->scrollback();

    // Determine top line based on scrollbar.
    int sbSize = sb.size();
    int sbValue = verticalScrollBar()->value();
    int linesFromScrollback = sbSize - sbValue; // how many scrollback lines above screen
    m_scrollOffset = sbSize - sbValue;

    // Build the list of rows to draw (scrollback + screen).
    for (int viewRow = 0; viewRow < m_rows; ++viewRow) {
        int docRow = sbValue + viewRow; // index into virtual (scrollback+screen)
        const QVector<TermCell> *rowPtr = nullptr;

        if (docRow < sbSize) {
            rowPtr = &sb[docRow];
        } else {
            int sRow = docRow - sbSize;
            if (sRow >= 0 && sRow < screen.size())
                rowPtr = &screen[sRow];
        }
        if (!rowPtr)
            continue;

        const QVector<TermCell> &row = *rowPtr;
        int y = viewRow * m_charHeight;

        for (int col = 0; col < row.size() && col < m_cols; ++col) {
            const TermCell &cell = row[col];
            int x = col * m_charWidth;

            QColor fg = cell.hasFg ? QColor::fromRgba(cell.fg) : m_defaultFg;
            QColor bg = cell.hasBg ? QColor::fromRgba(cell.bg) : m_defaultBg;
            if (cell.reverse)
                std::swap(fg, bg);

            const int docRow = sbValue + viewRow;
            const bool selected = positionIsSelected(QPoint(col, docRow));
            if (selected) {
                bg = palette().color(QPalette::Highlight);
                fg = palette().color(QPalette::HighlightedText);
            }

            // A double-width glyph (CJK / fullwidth / emoji) owns TWO cells,
            // and the cell after it is only a placeholder. Painting both of
            // them one cell wide is what made Chinese text overlap, so the
            // glyph gets a two-cell box and the placeholder draws nothing but
            // its background.
            const int cells = cell.wide ? 2 : 1;
            const int boxW = m_charWidth * cells;

            if (bg != m_defaultBg)
                p.fillRect(x, y, boxW, m_charHeight, bg);

            if (cell.continuation)
                continue;   // right half of the previous glyph: nothing to draw

            if (cell.ch != QChar(' ') || cell.hasBg) {
                QFont cf = m_font;
                cf.setBold(cell.bold);
                cf.setItalic(cell.italic);
                cf.setUnderline(cell.underline);
                p.setFont(cf);
                p.setPen(fg);
                // Centre the glyph inside its (one- or two-cell) box and clip
                // to that box, so a font whose CJK advance differs slightly
                // from 2x the Latin advance can never bleed into the
                // neighbouring cell.
                const QRect box(x, y, boxW, m_charHeight);
                p.save();
                p.setClipRect(box);
                p.drawText(box, Qt::AlignHCenter | Qt::AlignVCenter,
                           QString(cell.ch));
                p.restore();
            }
        }
    }

    // Draw cursor (only when at the bottom / live screen).
    if (m_parser->cursorVisible() && hasFocus()) {
        int curDocRow = sbSize + m_parser->cursorRow();
        int viewRow = curDocRow - sbValue;
        if (viewRow >= 0 && viewRow < m_rows) {
            int x = m_parser->cursorCol() * m_charWidth;
            int y = viewRow * m_charHeight;
            p.fillRect(x, y, m_charWidth, m_charHeight,
                       QColor(m_defaultFg.red(), m_defaultFg.green(),
                              m_defaultFg.blue(), 160));
        }
    }

    Q_UNUSED(linesFromScrollback);
}

QByteArray TerminalWidget::keyToBytes(QKeyEvent *event)
{
    const int key = event->key();
    const Qt::KeyboardModifiers mod = event->modifiers();

    // Ctrl + letter -> control code.
    if (mod.testFlag(Qt::ControlModifier) && key >= Qt::Key_A && key <= Qt::Key_Z) {
        char c = char(key - Qt::Key_A + 1);
        return QByteArray(1, c);
    }

    switch (key) {
    case Qt::Key_Return:
    case Qt::Key_Enter:    return "\r";
    case Qt::Key_Backspace:return "\x7f";
    case Qt::Key_Tab:      return "\t";
    case Qt::Key_Escape:   return "\x1b";
    case Qt::Key_Up:       return "\x1b[A";
    case Qt::Key_Down:     return "\x1b[B";
    case Qt::Key_Right:    return "\x1b[C";
    case Qt::Key_Left:     return "\x1b[D";
    case Qt::Key_Home:     return "\x1b[H";
    case Qt::Key_End:      return "\x1b[F";
    case Qt::Key_PageUp:   return "\x1b[5~";
    case Qt::Key_PageDown: return "\x1b[6~";
    case Qt::Key_Insert:   return "\x1b[2~";
    case Qt::Key_Delete:   return "\x1b[3~";
    case Qt::Key_F1:       return "\x1bOP";
    case Qt::Key_F2:       return "\x1bOQ";
    case Qt::Key_F3:       return "\x1bOR";
    case Qt::Key_F4:       return "\x1bOS";
    case Qt::Key_F5:       return "\x1b[15~";
    case Qt::Key_F6:       return "\x1b[17~";
    case Qt::Key_F7:       return "\x1b[18~";
    case Qt::Key_F8:       return "\x1b[19~";
    case Qt::Key_F9:       return "\x1b[20~";
    case Qt::Key_F10:      return "\x1b[21~";
    case Qt::Key_F11:      return "\x1b[23~";
    case Qt::Key_F12:      return "\x1b[24~";
    default: break;
    }

    if (!event->text().isEmpty())
        return event->text().toUtf8();

    return QByteArray();
}

void TerminalWidget::showEvent(QShowEvent *e)
{
    QAbstractScrollArea::showEvent(e);
    setFocus();
}

bool TerminalWidget::event(QEvent *e)
{
    // Intercept key presses (including Tab/Backtab which Qt would otherwise
    // consume for focus navigation) so every keystroke reaches the terminal.
    if (e->type() == QEvent::KeyPress) {
        keyPressEvent(static_cast<QKeyEvent *>(e));
        return true;
    }
    return QAbstractScrollArea::event(e);
}

void TerminalWidget::keyPressEvent(QKeyEvent *event)
{
    // Copy / paste shortcuts.
    if (event->modifiers().testFlag(Qt::ControlModifier) &&
        event->modifiers().testFlag(Qt::ShiftModifier)) {
        if (event->key() == Qt::Key_C) { copySelection(); return; }
        if (event->key() == Qt::Key_V) { pasteClipboard(); return; }
    }
    // Plain Ctrl+V also pastes. (The Edit menu's Ctrl+V accelerator normally
    // fires first and is routed back here by MainWindow::paste(); this branch
    // covers the case where the terminal has the keyboard grab.)
    if (event->modifiers() == Qt::ControlModifier && event->key() == Qt::Key_V) {
        pasteClipboard();
        return;
    }
    // With an active selection Ctrl+C copies it. Otherwise preserve the
    // conventional terminal Ctrl+C interrupt and send ETX to the session.
    if (event->modifiers() == Qt::ControlModifier && event->key() == Qt::Key_C &&
        m_hasSelection) {
        copySelection();
        return;
    }
    // Shift+Insert: the other universal paste gesture.
    if (event->modifiers().testFlag(Qt::ShiftModifier)
        && event->key() == Qt::Key_Insert) {
        pasteClipboard();
        return;
    }

    QByteArray bytes = keyToBytes(event);
    if (!bytes.isEmpty()) {
        // Scroll to bottom on input.
        clearSelection();
        verticalScrollBar()->setValue(verticalScrollBar()->maximum());
        emit dataEntered(bytes);
        event->accept();
        return;
    }
    QAbstractScrollArea::keyPressEvent(event);
}

void TerminalWidget::inputMethodEvent(QInputMethodEvent *event)
{
    const QString commit = event->commitString();
    if (!commit.isEmpty()) {
        clearSelection();
        verticalScrollBar()->setValue(verticalScrollBar()->maximum());
        emit dataEntered(commit.toUtf8());
    }
    event->accept();
}

QVariant TerminalWidget::inputMethodQuery(Qt::InputMethodQuery query) const
{
    if (query == Qt::ImCursorRectangle) {
        // Position the IME candidate window near the cursor.
        int x = m_parser->cursorCol() * m_charWidth;
        int sbSize = m_parser->scrollbackSize();
        int sbValue = verticalScrollBar()->value();
        int viewRow = (sbSize + m_parser->cursorRow()) - sbValue;
        int y = viewRow * m_charHeight;
        return QRect(x, y, m_charWidth, m_charHeight);
    }
    return QAbstractScrollArea::inputMethodQuery(query);
}

const QVector<TermCell> *TerminalWidget::documentRow(int docRow) const
{
    const auto &scrollback = m_parser->scrollback();
    if (docRow >= 0 && docRow < scrollback.size())
        return &scrollback[docRow];

    const int screenRow = docRow - scrollback.size();
    const auto &screen = m_parser->screen();
    if (screenRow >= 0 && screenRow < screen.size())
        return &screen[screenRow];
    return nullptr;
}

QPoint TerminalWidget::textPositionAt(const QPointF &viewportPos) const
{
    const int viewRow = qBound(0, int(viewportPos.y()) / qMax(1, m_charHeight),
                               qMax(0, m_rows - 1));
    const int docRow = verticalScrollBar()->value() + viewRow;
    const QVector<TermCell> *row = documentRow(docRow);
    if (!row || row->isEmpty())
        return QPoint(0, docRow);

    if (viewportPos.x() <= 0)
        return QPoint(0, docRow);
    if (viewportPos.x() >= viewport()->width())
        return QPoint(row->size(), docRow);

    const int cell = qBound(0, int(viewportPos.x()) / qMax(1, m_charWidth),
                            row->size() - 1);
    int column = cell;
    if ((*row)[cell].continuation) {
        column = cell + 1;
    } else if (!(*row)[cell].wide) {
        const int withinCell = int(viewportPos.x()) - cell * m_charWidth;
        if (withinCell >= m_charWidth / 2)
            ++column;
    }
    return QPoint(qBound(0, column, row->size()), docRow);
}

bool TerminalWidget::positionIsSelected(const QPoint &position) const
{
    if (!m_hasSelection)
        return false;

    QPoint start = m_selStart;
    QPoint end = m_selEnd;
    if (start.y() > end.y() || (start.y() == end.y() && start.x() > end.x()))
        std::swap(start, end);

    if (position.y() < start.y() || position.y() > end.y())
        return false;
    if (start.y() == end.y())
        return position.x() >= start.x() && position.x() < end.x();
    if (position.y() == start.y())
        return position.x() >= start.x();
    if (position.y() == end.y())
        return position.x() < end.x();
    return true;
}

void TerminalWidget::clearSelection()
{
    m_selecting = false;
    m_hasSelection = false;
    m_selectionScrollTimer->stop();
    viewport()->update();
}

void TerminalWidget::updateDragSelection(const QPoint &viewportPos)
{
    m_lastDragPos = viewportPos;
    m_selEnd = textPositionAt(viewportPos);
    m_hasSelection = (m_selStart != m_selEnd);

    const bool outsideVertically = viewportPos.y() < 0 ||
                                   viewportPos.y() >= viewport()->height();
    if (outsideVertically && !m_selectionScrollTimer->isActive())
        m_selectionScrollTimer->start();
    else if (!outsideVertically)
        m_selectionScrollTimer->stop();
    viewport()->update();
}

void TerminalWidget::autoScrollSelection()
{
    if (!m_selecting) {
        m_selectionScrollTimer->stop();
        return;
    }

    QScrollBar *bar = verticalScrollBar();
    if (m_lastDragPos.y() < 0)
        bar->setValue(bar->value() - 1);
    else if (m_lastDragPos.y() >= viewport()->height())
        bar->setValue(bar->value() + 1);
    m_selEnd = textPositionAt(m_lastDragPos);
    m_hasSelection = (m_selStart != m_selEnd);
    viewport()->update();
}

void TerminalWidget::mousePressEvent(QMouseEvent *event)
{
    if (event->button() == Qt::LeftButton) {
        clearSelection();
        m_selecting = true;
        m_lastDragPos = event->position().toPoint();
        m_selStart = textPositionAt(event->position());
        m_selEnd = m_selStart;
        event->accept();
    } else if (event->button() == Qt::MiddleButton) {
        pasteClipboard();
        event->accept();
    } else if (event->button() == Qt::RightButton) {
        pasteClipboard();
        event->accept();
    } else {
        QAbstractScrollArea::mousePressEvent(event);
    }
    setFocus();
}

void TerminalWidget::mouseMoveEvent(QMouseEvent *event)
{
    if (m_selecting) {
        updateDragSelection(event->position().toPoint());
        event->accept();
        return;
    }
    QAbstractScrollArea::mouseMoveEvent(event);
}

void TerminalWidget::mouseReleaseEvent(QMouseEvent *event)
{
    if (event->button() == Qt::LeftButton && m_selecting) {
        updateDragSelection(event->position().toPoint());
        m_selecting = false;
        m_selectionScrollTimer->stop();
        if (m_hasSelection)
            copySelection();
        event->accept();
        return;
    }
    QAbstractScrollArea::mouseReleaseEvent(event);
}

void TerminalWidget::selectWordAt(const QPointF &viewportPos)
{
    const QPoint position = textPositionAt(viewportPos);
    const QVector<TermCell> *row = documentRow(position.y());
    if (!row || row->isEmpty()) {
        clearSelection();
        return;
    }

    int column = qBound(0, int(viewportPos.x()) / qMax(1, m_charWidth),
                        row->size() - 1);
    if ((*row)[column].continuation && column > 0)
        --column;
    const QChar selectedChar = (*row)[column].ch;
    if (selectedChar.isSpace()) {
        clearSelection();
        return;
    }

    auto wordClass = [](QChar ch) {
        if (ch.isLetterOrNumber() || ch == QLatin1Char('_')) return 1;
        if (termCharIsWide(ch.unicode())) return 2;
        return 3;
    };
    const int selectedClass = wordClass(selectedChar);
    auto matches = [&](int cell) {
        if (cell < 0 || cell >= row->size() || (*row)[cell].continuation)
            return false;
        const QChar ch = (*row)[cell].ch;
        return wordClass(ch) == selectedClass &&
               (selectedClass != 3 || ch == selectedChar);
    };
    auto previousCell = [&](int cell) {
        int previous = cell - 1;
        if (previous >= 0 && (*row)[previous].continuation)
            --previous;
        return previous;
    };
    auto nextCell = [&](int cell) {
        return cell + ((*row)[cell].wide ? 2 : 1);
    };

    int start = column;
    for (int previous = previousCell(start); matches(previous);
         previous = previousCell(start))
        start = previous;

    int last = column;
    for (int next = nextCell(last); matches(next); next = nextCell(last))
        last = next;

    m_selStart = QPoint(start, position.y());
    m_selEnd = QPoint(qMin(row->size(), nextCell(last)), position.y());
    m_hasSelection = true;
    viewport()->update();
}

void TerminalWidget::mouseDoubleClickEvent(QMouseEvent *event)
{
    if (event->button() == Qt::LeftButton) {
        m_selecting = false;
        m_selectionScrollTimer->stop();
        selectWordAt(event->position());
        if (m_hasSelection)
            copySelection();
        setFocus();
        event->accept();
        return;
    }
    QAbstractScrollArea::mouseDoubleClickEvent(event);
}

// --- Clipboard entry points used by the Edit menu --------------------------
void TerminalWidget::pasteClipboard()
{
    QString clip = QApplication::clipboard()->text();
    if (clip.isEmpty())
        return;
    // Terminals expect CR line endings; a Windows clipboard carries CRLF and
    // pasting that would make the remote shell see a blank line after every
    // command.
    clip.replace(QStringLiteral("\r\n"), QStringLiteral("\r"));
    clip.replace(QLatin1Char('\n'), QLatin1Char('\r'));
    // The click location only opens the menu. Terminal input is always sent
    // to the active remote cursor, so pasted text follows the current prompt.
    clearSelection();
    verticalScrollBar()->setValue(verticalScrollBar()->maximum());
    emit dataEntered(clip.toUtf8());
}

void TerminalWidget::copySelectionToClipboard()
{
    copySelection();
}

void TerminalWidget::copySelectionOrInterrupt()
{
    if (m_hasSelection)
        copySelection();
    else
        emit dataEntered(QByteArray(1, '\x03'));
}

void TerminalWidget::selectAllVisible()
{
    const int sbSize = m_parser->scrollbackSize();
    m_selStart = QPoint(0, 0);
    m_selEnd = QPoint(m_cols, sbSize + qMax(0, m_parser->rows() - 1));
    m_hasSelection = true;
    viewport()->update();
}

void TerminalWidget::copySelection()
{
    if (!m_hasSelection)
        return;

    QPoint a = m_selStart;
    QPoint b = m_selEnd;
    if (a.y() > b.y() || (a.y() == b.y() && a.x() > b.x()))
        std::swap(a, b);

    QString out;
    int lastRow = b.y();
    if (b.x() == 0 && lastRow > a.y())
        --lastRow;
    for (int docRow = a.y(); docRow <= lastRow; ++docRow) {
        const QVector<TermCell> *rowPtr = documentRow(docRow);
        if (!rowPtr)
            continue;

        const int startCol = qBound(0, docRow == a.y() ? a.x() : 0,
                                    rowPtr->size());
        const int endCol = qBound(0, docRow == b.y() ? b.x() : rowPtr->size(),
                                  rowPtr->size());
        QString line;
        for (int c = startCol; c < endCol; ++c) {
            if (!(*rowPtr)[c].continuation)
                line.append((*rowPtr)[c].ch);
        }
        if (endCol == rowPtr->size())
            while (line.endsWith(QLatin1Char(' '))) line.chop(1);
        out += line;
        if (docRow != lastRow)
            out += "\n";
    }

    if (!out.isEmpty())
        QApplication::clipboard()->setText(out);
}

void TerminalWidget::wheelEvent(QWheelEvent *event)
{
    int delta = event->angleDelta().y();
    int step = (delta > 0 ? -3 : 3);
    verticalScrollBar()->setValue(verticalScrollBar()->value() + step);
    viewport()->update();
    event->accept();
}

#ifndef QTCOMPAT_H
#define QTCOMPAT_H

#include <QImage>

// ---------------------------------------------------------------------------
// QImage::flipped() only exists from Qt 6.9 onwards; older Qt versions (such as
// the 6.7 series used for the Android build) call the same operation
// mirrored(). Keeping the difference in one helper lets the same sources build
// against both.
// ---------------------------------------------------------------------------
inline QImage tpFlipped(const QImage &image, Qt::Orientations orientation)
{
#if QT_VERSION >= QT_VERSION_CHECK(6, 9, 0)
    return image.flipped(orientation);
#else
    return image.mirrored(orientation & Qt::Horizontal,
                          orientation & Qt::Vertical);
#endif
}

#endif // QTCOMPAT_H

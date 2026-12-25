#include "smbprovider.h"
#include "streamproxy.h"

#ifdef Q_OS_ANDROID

#include <QDateTime>
#include <QFile>
#include <QFileInfo>
#include <QMutex>
#include <QMutexLocker>
#include <QThreadPool>
#include <QTimer>

#include <fcntl.h>

#ifdef TP_HAVE_LIBSMB2
#  include <smb2/smb2.h>
#  include <smb2/libsmb2.h>
#endif

// ---------------------------------------------------------------------------
// Shared-folder (SMB2/SMB3) provider for Android.
//
// Android ships no SMB filesystem client, so unlike the desktop build (which
// simply hands a UNC path to Win32/QDir) this implementation speaks SMB
// directly through libsmb2. The endpoint accepts both spellings users type:
//     smb://server/share
//     \\server\share
// and every other path is relative to the share root.
//
// Transfers are chunked with progress reporting and honour cancelTransfers()
// between chunks, mirroring the desktop provider's contract.
// ---------------------------------------------------------------------------

#ifdef TP_HAVE_LIBSMB2

struct SmbShareProvider::AndroidState
{
    smb2_context *ctx = nullptr;
    QString server;
    QString share;
    QMutex mutex;   // serialises context access (StreamProxy reads off-thread)
};

namespace {

bool parseBase(const QString &base, QString &server, QString &share)
{
    QString text = base.trimmed();
    if (text.startsWith(QStringLiteral("smb://"), Qt::CaseInsensitive))
        text = text.mid(6);
    text.replace('\\', '/');
    while (text.startsWith('/'))
        text.remove(0, 1);
    while (text.endsWith('/'))
        text.chop(1);

    const QStringList parts = text.split('/', Qt::SkipEmptyParts);
    if (parts.size() < 2)
        return false;
    server = parts.at(0);
    share = parts.at(1);
    return true;
}

// Provider-relative path ("/dir/file") -> absolute path inside the share.
QByteArray sharePath(const QString &relative)
{
    QString path = relative;
    path.replace('\\', '/');
    if (!path.startsWith('/'))
        path.prepend('/');
    while (path.startsWith(QStringLiteral("//")))
        path.remove(0, 1);
    return path.toUtf8();
}

} // namespace

SmbShareProvider::~SmbShareProvider()
{
    if (m_state) {
        if (m_state->ctx) {
            smb2_disconnect_share(m_state->ctx);
            smb2_destroy_context(m_state->ctx);
            m_state->ctx = nullptr;
        }
        delete m_state;
        m_state = nullptr;
    }
}

void *SmbShareProvider::androidEnsureContext(QString &err)
{
    if (!m_state)
        m_state = new AndroidState;
    if (m_state->ctx)
        return m_state->ctx;

    QString server;
    QString share;
    if (!parseBase(m_base, server, share)) {
        err = tr("Invalid share address: %1\nUse smb://server/share").arg(m_base);
        return nullptr;
    }

    smb2_context *ctx = smb2_init_context();
    if (!ctx) {
        err = tr("Cannot create SMB context.");
        return nullptr;
    }
    smb2_set_security_mode(ctx, SMB2_NEGOTIATE_SIGNING_ENABLED);

    const QByteArray user = m_user.toUtf8();
    const QByteArray pass = m_pass.toUtf8();
    if (!user.isEmpty())
        smb2_set_user(ctx, user.constData());
    if (!pass.isEmpty())
        smb2_set_password(ctx, pass.constData());

    const QByteArray host = server.toUtf8();
    const QByteArray tree = share.toUtf8();
    if (smb2_connect_share(ctx, host.constData(), tree.constData(),
                           user.isEmpty() ? nullptr : user.constData()) != 0) {
        err = tr("Cannot connect to //%1/%2: %3")
                  .arg(server, share, QString::fromUtf8(smb2_get_error(ctx)));
        smb2_destroy_context(ctx);
        return nullptr;
    }

    m_state->ctx = ctx;
    m_state->server = server;
    m_state->share = share;
    return ctx;
}

void SmbShareProvider::list(const QString &path)
{
    QTimer::singleShot(0, this, [this, path]() {
        QString err;
        auto *ctx = static_cast<smb2_context *>(androidEnsureContext(err));
        if (!ctx) {
            emit errorOccurred(err);
            return;
        }
        QMutexLocker lock(&m_state->mutex);

        const QByteArray dir = sharePath(path);
        struct smb2dir *handle = smb2_opendir(ctx, dir.constData());
        if (!handle) {
            emit errorOccurred(tr("Cannot list %1: %2")
                                   .arg(path, QString::fromUtf8(smb2_get_error(ctx))));
            return;
        }

        QVector<CloudEntry> out;
        struct smb2dirent *ent;
        while ((ent = smb2_readdir(ctx, handle)) != nullptr) {
            const QString name = QString::fromUtf8(ent->name);
            if (name == QLatin1String(".") || name == QLatin1String(".."))
                continue;
            CloudEntry entry;
            entry.name = name;
            QString rel = path;
            if (!rel.endsWith('/'))
                rel += '/';
            rel += name;
            entry.path = rel;
            entry.isDir = (ent->st.smb2_type == SMB2_TYPE_DIRECTORY);
            entry.size = qint64(ent->st.smb2_size);
            entry.modified = QDateTime::fromSecsSinceEpoch(qint64(ent->st.smb2_mtime));
            out.push_back(entry);
        }
        smb2_closedir(ctx, handle);
        emit listed(path, out);
    });
}

void SmbShareProvider::download(const QString &remotePath, const QString &localPath)
{
    m_cancel = false;
    QTimer::singleShot(0, this, [this, remotePath, localPath]() {
        QString err;
        auto *ctx = static_cast<smb2_context *>(androidEnsureContext(err));
        if (!ctx) {
            emit errorOccurred(err);
            return;
        }
        QMutexLocker lock(&m_state->mutex);

        const QByteArray remote = sharePath(remotePath);
        struct smb2fh *fh = smb2_open(ctx, remote.constData(), O_RDONLY);
        if (!fh) {
            emit errorOccurred(tr("Cannot open %1: %2")
                                   .arg(remotePath, QString::fromUtf8(smb2_get_error(ctx))));
            return;
        }

        struct smb2_stat_64 st;
        qint64 total = 0;
        if (smb2_fstat(ctx, fh, &st) == 0)
            total = qint64(st.smb2_size);

        QFile dst(localPath);
        if (!dst.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            smb2_close(ctx, fh);
            emit errorOccurred(tr("Cannot write local file: %1").arg(localPath));
            return;
        }

        QByteArray buffer(256 * 1024, Qt::Uninitialized);
        qint64 done = 0;
        bool failed = false;
        for (;;) {
            if (m_cancel) {
                m_cancel = false;
                dst.close();
                dst.remove();
                smb2_close(ctx, fh);
                return;
            }
            const int len = smb2_read(ctx, fh,
                                      reinterpret_cast<uint8_t *>(buffer.data()),
                                      uint32_t(buffer.size()));
            if (len < 0) {
                failed = true;
                break;
            }
            if (len == 0)
                break;
            dst.write(buffer.constData(), len);
            done += len;
            emit downloadProgress(done, total);
        }
        smb2_close(ctx, fh);
        dst.close();

        if (failed) {
            dst.remove();
            emit errorOccurred(tr("Download failed: %1")
                                   .arg(QString::fromUtf8(smb2_get_error(ctx))));
            return;
        }
        emit downloadFinished(remotePath, localPath);
    });
}

void SmbShareProvider::upload(const QString &localPath, const QString &remoteDir)
{
    m_cancel = false;
    QTimer::singleShot(0, this, [this, localPath, remoteDir]() {
        QString err;
        auto *ctx = static_cast<smb2_context *>(androidEnsureContext(err));
        if (!ctx) {
            emit errorOccurred(err);
            return;
        }
        QMutexLocker lock(&m_state->mutex);

        QFile src(localPath);
        if (!src.open(QIODevice::ReadOnly)) {
            emit errorOccurred(tr("Cannot read local file: %1").arg(localPath));
            return;
        }
        const qint64 total = src.size();

        QString rel = remoteDir;
        if (!rel.endsWith('/'))
            rel += '/';
        rel += QFileInfo(localPath).fileName();
        const QByteArray remote = sharePath(rel);

        struct smb2fh *fh = smb2_open(ctx, remote.constData(),
                                      O_WRONLY | O_CREAT | O_TRUNC);
        if (!fh) {
            src.close();
            emit errorOccurred(tr("Cannot write %1: %2")
                                   .arg(rel, QString::fromUtf8(smb2_get_error(ctx))));
            return;
        }

        QByteArray buffer(256 * 1024, Qt::Uninitialized);
        qint64 done = 0;
        bool failed = false;
        emit uploadProgress(localPath, 0, total);
        for (;;) {
            if (m_cancel) {
                m_cancel = false;
                smb2_close(ctx, fh);
                src.close();
                return;
            }
            const qint64 got = src.read(buffer.data(), buffer.size());
            if (got <= 0)
                break;
            const int written = smb2_write(
                ctx, fh, reinterpret_cast<const uint8_t *>(buffer.constData()),
                uint32_t(got));
            if (written < 0) {
                failed = true;
                break;
            }
            done += got;
            emit uploadProgress(localPath, done, total);
        }
        smb2_close(ctx, fh);
        src.close();

        if (failed) {
            emit errorOccurred(tr("Upload failed: %1")
                                   .arg(QString::fromUtf8(smb2_get_error(ctx))));
            return;
        }
        emit uploadFinished(localPath, remoteDir);
    });
}

void SmbShareProvider::makeDir(const QString &remoteDir, const QString &name)
{
    QTimer::singleShot(0, this, [this, remoteDir, name]() {
        QString err;
        auto *ctx = static_cast<smb2_context *>(androidEnsureContext(err));
        if (!ctx) {
            emit errorOccurred(err);
            return;
        }
        QMutexLocker lock(&m_state->mutex);

        QString rel = remoteDir;
        if (!rel.endsWith('/'))
            rel += '/';
        rel += name;
        const QByteArray remote = sharePath(rel);
        if (smb2_mkdir(ctx, remote.constData()) != 0) {
            emit errorOccurred(tr("Cannot create folder %1: %2")
                                   .arg(rel, QString::fromUtf8(smb2_get_error(ctx))));
            return;
        }
        emit operationFinished();
    });
}

void SmbShareProvider::remove(const QString &remotePath)
{
    QTimer::singleShot(0, this, [this, remotePath]() {
        QString err;
        auto *ctx = static_cast<smb2_context *>(androidEnsureContext(err));
        if (!ctx) {
            emit errorOccurred(err);
            return;
        }
        QMutexLocker lock(&m_state->mutex);

        const QByteArray remote = sharePath(remotePath);
        struct smb2_stat_64 st;
        int rc;
        if (smb2_stat(ctx, remote.constData(), &st) == 0 &&
            st.smb2_type == SMB2_TYPE_DIRECTORY) {
            rc = smb2_rmdir(ctx, remote.constData());
        } else {
            rc = smb2_unlink(ctx, remote.constData());
        }
        if (rc != 0) {
            emit errorOccurred(tr("Cannot delete %1: %2")
                                   .arg(remotePath, QString::fromUtf8(smb2_get_error(ctx))));
            return;
        }
        emit operationFinished();
    });
}

void SmbShareProvider::rename(const QString &remotePath, const QString &newName)
{
    QTimer::singleShot(0, this, [this, remotePath, newName]() {
        QString err;
        auto *ctx = static_cast<smb2_context *>(androidEnsureContext(err));
        if (!ctx) {
            emit errorOccurred(err);
            return;
        }
        QMutexLocker lock(&m_state->mutex);

        QString parent = remotePath;
        const int slash = parent.lastIndexOf('/');
        parent = slash >= 0 ? parent.left(slash) : QString();
        if (!parent.endsWith('/'))
            parent += '/';
        parent += newName;

        const QByteArray from = sharePath(remotePath);
        const QByteArray to = sharePath(parent);
        if (smb2_rename(ctx, from.constData(), to.constData()) != 0) {
            emit errorOccurred(tr("Cannot rename %1: %2")
                                   .arg(remotePath, QString::fromUtf8(smb2_get_error(ctx))));
            return;
        }
        emit operationFinished();
    });
}

void SmbShareProvider::resolveStreamUrl(const QString &remotePath)
{
    QTimer::singleShot(0, this, [this, remotePath]() {
        QString err;
        auto *ctx = static_cast<smb2_context *>(androidEnsureContext(err));
        if (!ctx) {
            emit streamFailed(remotePath, err);
            return;
        }

        struct smb2_stat_64 st;
        {
            QMutexLocker lock(&m_state->mutex);
            const QByteArray remote = sharePath(remotePath);
            if (smb2_stat(ctx, remote.constData(), &st) != 0 ||
                st.smb2_type == SMB2_TYPE_DIRECTORY) {
                emit streamFailed(remotePath,
                                  tr("Cannot read shared file: %1").arg(remotePath));
                return;
            }
        }

        AndroidState *state = m_state;
        const QByteArray remoteBytes = sharePath(remotePath);
        const QString name = QFileInfo(remotePath).fileName();

        const QString url = StreamProxy::instance()->publishSource(
            name, this, qint64(st.smb2_size),
            [state, remoteBytes](const StreamRequest &request) {
                // StreamProxy worker thread; the mutex serialises the context.
                const auto &response = request.response;
                if (response->isCancelled())
                    return;
                QMutexLocker lock(&state->mutex);
                struct smb2fh *fh =
                    smb2_open(state->ctx, remoteBytes.constData(), O_RDONLY);
                if (!fh) {
                    response->fail();
                    return;
                }
                if (!response->begin()) {
                    smb2_close(state->ctx, fh);
                    return;
                }
                QByteArray buffer(64 * 1024, Qt::Uninitialized);
                qint64 offset = request.start;
                qint64 remaining = request.length;
                while (remaining > 0 && !response->isCancelled()) {
                    const uint32_t want = uint32_t(qMin<qint64>(buffer.size(), remaining));
                    const int len = smb2_pread(
                        state->ctx, fh, reinterpret_cast<uint8_t *>(buffer.data()),
                        want, uint64_t(offset));
                    if (len <= 0) {
                        response->fail();
                        smb2_close(state->ctx, fh);
                        return;
                    }
                    if (!response->write(QByteArray(buffer.constData(), len))) {
                        smb2_close(state->ctx, fh);
                        return;
                    }
                    offset += len;
                    remaining -= len;
                }
                smb2_close(state->ctx, fh);
                response->finish();
            });

        if (url.isEmpty())
            emit streamFailed(remotePath, tr("Local stream relay unavailable."));
        else
            emit streamUrlReady(remotePath, url);
    });
}

#else // !TP_HAVE_LIBSMB2 ------------------------------------------------
//
// libsmb2 was not cross-compiled: keep the feature visible but report clearly
// that this build cannot reach SMB shares.
//
struct SmbShareProvider::AndroidState {};

SmbShareProvider::~SmbShareProvider() = default;

void *SmbShareProvider::androidEnsureContext(QString &err)
{
    err = tr("This build was compiled without the SMB client library "
             "(libsmb2).");
    return nullptr;
}

void SmbShareProvider::list(const QString &)
{
    emit errorOccurred(tr("SMB support is not compiled into this build."));
}

void SmbShareProvider::download(const QString &remotePath, const QString &)
{
    emit errorOccurred(tr("SMB support is not compiled into this build."));
    Q_UNUSED(remotePath);
}

void SmbShareProvider::upload(const QString &, const QString &)
{
    emit errorOccurred(tr("SMB support is not compiled into this build."));
}

void SmbShareProvider::makeDir(const QString &, const QString &)
{
    emit errorOccurred(tr("SMB support is not compiled into this build."));
}

void SmbShareProvider::remove(const QString &)
{
    emit errorOccurred(tr("SMB support is not compiled into this build."));
}

void SmbShareProvider::rename(const QString &, const QString &)
{
    emit errorOccurred(tr("SMB support is not compiled into this build."));
}

void SmbShareProvider::resolveStreamUrl(const QString &remotePath)
{
    emit streamFailed(remotePath, tr("SMB support is not compiled into this build."));
}

#endif // TP_HAVE_LIBSMB2

#endif // Q_OS_ANDROID

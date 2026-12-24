#include "ftpprovider.h"
#include "streamproxy.h"

#include <QThread>
#include <QThreadPool>
#include <QTcpSocket>
#include <QSslSocket>
#include <QSslConfiguration>
#include <QHostAddress>
#include <QElapsedTimer>
#include <QHash>
#include <QFile>
#include <QSaveFile>
#include <QFileInfo>
#include <QDateTime>
#include <QRegularExpression>
#include <QStringList>

#include <atomic>
#include <functional>
#include <memory>

namespace {
constexpr int ConnectTimeout = 8000;
constexpr int PollInterval = 200;
constexpr qint64 ChunkSize = 64 * 1024;
constexpr qint64 ReadBufferSize = 256 * 1024;

bool validFtpLine(const QString &text)
{
    return !text.contains(QLatin1Char('\r')) && !text.contains(QLatin1Char('\n'))
        && !text.contains(QChar::Null);
}
}

// ===========================================================================
//  FtpWorker — owns the control-channel QTcpSocket; lives on its own thread.
//  Uses simple blocking reads (waitForReadyRead/waitForConnected) since this
//  thread has no other purpose and FTP's control protocol is a plain
//  request/single- or multi-line-reply exchange.
// ===========================================================================
class FtpWorker : public QObject
{
    Q_OBJECT
public:
    using Security = FtpProvider::Security;

    FtpWorker(const QString &host, int port, const QString &user, const QString &pass,
              Security security, std::function<bool()> cancelled = {})
        : m_host(host), m_port(port), m_user(user), m_pass(pass), m_security(security),
          m_cancelled(std::move(cancelled)) {}

    ~FtpWorker() override { closeAll(); }

    // Set from the provider (GUI) thread when the user cancels; the blocking
    // download/upload loops poll it and bail out. Atomic => lock-free & safe.
    void requestCancel() { m_cancel.store(true); }
    void requestStop() { m_stop.store(true); }

    void stream(const QString &path, const StreamProxy::StreamRequest &request)
    {
        const auto &response = request.response;
        if (response->isCancelled())
            return;

        QString failure;
        if (!ensureConnected(&failure)) {
            response->fail();
            return;
        }
        auto data = beginTransfer(QStringLiteral("RETR ") + path, request.start, failure);
        if (!data) {
            response->fail();
            return;
        }
        if (!response->begin())
            return;
        qint64 remaining = request.length;
        while (remaining > 0) {
            const QByteArray chunk = readChunk(*data, qMin(remaining, ChunkSize));
            if (chunk.isEmpty()) {
                if (!response->isCancelled()) response->fail();
                return;
            }
            if (!response->write(chunk))
                return;
            remaining -= chunk.size();
        }
        // FTP REST specifies a start only. Abort this dedicated session once
        // the requested length is sent; the browser's session stays in sync.
        data->abort();
        response->finish();
    }

public slots:
    void doResolveStreamSize(const QString &path)
    {
        QString failure;
        if (!ensureConnected(&failure)) {
            emit streamError(path, failure);
            return;
        }
        if (!sendCmd(QStringLiteral("SIZE ") + path)) {
            emit streamError(path, tr("Cannot request the FTP file size."));
            return;
        }
        const QString reply = readReply();
        bool ok = false;
        const qint64 size = reply.startsWith(QStringLiteral("213 "))
                              ? reply.mid(4).trimmed().toLongLong(&ok) : -1;
        if (ok && size >= 0) {
            emit streamSize(path, size);
            return;
        }
        // Older servers can list an exact byte size while not implementing
        // SIZE. Use only the most recent listing and don't mask a missing file.
        if ((reply.startsWith("500 ") || reply.startsWith("502 ") || reply.startsWith("504 "))
            && m_listedSizes.contains(path)) {
            emit streamSize(path, m_listedSizes.value(path));
            return;
        }
        emit streamError(path, tr("The FTP server did not report the file size (SIZE)."));
    }

    void doList(const QString &path)
    {
        if (!ensureConnected()) return;
        QString failure;
        auto data = beginTransfer(QStringLiteral("LIST ") + path, 0, failure);
        if (!data) { emit error(failure); return; }
        QByteArray listing;
        while (true) {
            const QByteArray chunk = readChunk(*data, ChunkSize);
            if (chunk.isEmpty()) break;
            listing += chunk;
        }
        if (!completeDownload(*data)) {
            emit error(tr("FTP directory listing did not complete."));
            return;
        }

        QVector<CloudEntry> out;
        QHash<QString, qint64> sizes;
        const QStringList lines = QString::fromUtf8(listing).split("\r\n", Qt::SkipEmptyParts);
        // Unix-style LIST line, e.g.:
        //   drwxr-xr-x  2 user group 4096 Jan 01 12:00 dirname
        //   -rw-r--r--  1 user group 1234 Jan 01 12:00 file.txt
        static const QRegularExpression re(
            "^([\\-dl])\\S{9}\\s+\\S+\\s+\\S+\\s+\\S+\\s+(\\d+)\\s+(\\S+\\s+\\S+\\s+\\S+)\\s+(.+)$");
        for (const QString &line : lines) {
            auto m = re.match(line);
            CloudEntry e;
            bool sizeValid = false;
            if (m.hasMatch()) {
                e.isDir = (m.captured(1) == "d");
                e.size = m.captured(2).toLongLong(&sizeValid);
                e.name = m.captured(4).trimmed();
            } else {
                // Fallback: MS-DOS style LIST (some FTP servers), e.g.:
                //   01-01-24  12:00PM   <DIR>          dirname
                //   01-01-24  12:00PM         1234 file.txt
                static const QRegularExpression dosRe(
                    "^\\S+\\s+\\S+\\s+(<DIR>|\\d+)\\s+(.+)$");
                auto dm = dosRe.match(line);
                if (!dm.hasMatch())
                    continue;
                e.isDir = (dm.captured(1) == "<DIR>");
                e.size = e.isDir ? 0 : dm.captured(1).toLongLong(&sizeValid);
                e.name = dm.captured(2).trimmed();
            }
            if (e.name.isEmpty() || e.name == "." || e.name == "..")
                continue;
            QString rel = path;
            if (!rel.endsWith('/')) rel += '/';
            rel += e.name;
            e.path = rel;
            if (!e.isDir && sizeValid) sizes.insert(e.path, e.size);
            out.push_back(e);
        }
        m_listedSizes = std::move(sizes);
        emit listed(path, out);
    }

    void doDownload(const QString &remotePath, const QString &localPath)
    {
        m_cancel.store(false);              // fresh operation
        if (!ensureConnected()) return;
        QString failure;
        auto data = beginTransfer(QStringLiteral("RETR ") + remotePath, 0, failure);
        if (!data) { emit error(failure); return; }
        QSaveFile dst(localPath);
        if (!dst.open(QIODevice::WriteOnly)) {
            m_ctrl->abort();
            emit error(tr("Cannot write local file: %1").arg(localPath));
            return;
        }
        qint64 done = 0;
        while (true) {
            const QByteArray chunk = readChunk(*data, ChunkSize, true);
            if (chunk.isEmpty()) break;
            if (dst.write(chunk) != chunk.size()) {
                m_ctrl->abort();
                emit error(tr("Cannot write local file: %1").arg(localPath));
                return;
            }
            done += chunk.size();
            emit downloadProgress(done, done); // FTP LIST doesn't give total size upfront
        }
        if (m_cancel.load()) {
            m_ctrl->abort();
            return;
        }
        if (!completeDownload(*data)) {
            emit error(tr("FTP download did not complete."));
            return;
        }
        if (!dst.commit()) {
            emit error(tr("Cannot write local file: %1").arg(localPath));
            return;
        }
        emit downloadFinished(remotePath, localPath);
    }

    void doUpload(const QString &localPath, const QString &remoteDir)
    {
        m_cancel.store(false);              // fresh operation
        if (!ensureConnected()) return;
        QFile src(localPath);
        if (!src.open(QIODevice::ReadOnly)) {
            emit error(tr("Cannot read local file: %1").arg(localPath));
            return;
        }
        const QString name = QFileInfo(localPath).fileName();
        QString rel = remoteDir;
        if (!rel.endsWith('/')) rel += '/';
        rel += name;

        const qint64 total = src.size();
        QString partial = rel + QStringLiteral(".terminalpp.part");
        qint64 done = 0;
        // SIZE + APPE is widely supported by FTP servers and lets a retry keep
        // the already uploaded sidecar. A mismatched sidecar is never deleted:
        // a new name is used so another client cannot lose data.
        if (!sendCmd("SIZE " + partial)) {
            emit error(tr("Cannot request the FTP file size."));
            return;
        }
        const QString sizeReply = readReply();
        if (sizeReply.startsWith("213")) {
            bool ok = false;
            const qint64 remoteBytes = sizeReply.mid(3).trimmed().toLongLong(&ok);
            if (ok && remoteBytes >= 0 && remoteBytes <= total && src.seek(remoteBytes))
                done = remoteBytes;
            else
                partial += QStringLiteral(".%1").arg(QDateTime::currentMSecsSinceEpoch());
        }

        QString failure;
        auto data = beginTransfer((done > 0 ? "APPE " : "STOR ") + partial, 0, failure);
        if (!data) { emit error(failure); return; }
        emit uploadProgress(localPath, done, total);
        while (!src.atEnd()) {
            if (m_cancel.load()) {          // user canceled -> stop immediately
                m_ctrl->abort();
                return;
            }
            QByteArray chunk = src.read(65536);
            if (chunk.isEmpty() || data->write(chunk) != chunk.size() || !flushWrites(*data)) {
                m_ctrl->abort();
                emit error(tr("Write error while uploading to: %1").arg(partial));
                return;
            }
            done += chunk.size();
            emit uploadProgress(localPath, done, total);
        }
        src.close();
        data->disconnectFromHost();
        if (data->state() != QAbstractSocket::UnconnectedState)
            data->waitForDisconnected(ConnectTimeout);
        const QString complete = readReply(); // 226 Transfer complete
        if (!complete.startsWith("226") && !complete.startsWith("250")) {
            emit error(tr("FTP upload did not complete: %1").arg(complete));
            return;
        }
        if (!sendCmd("RNFR " + partial)) {
            emit error(tr("FTP upload completed but could not finalize remote file: %1").arg(partial));
            return;
        }
        const QString renameFrom = readReply();
        if (!renameFrom.startsWith("350")) {
            emit error(tr("FTP upload completed but could not finalize remote file: %1").arg(renameFrom));
            return;
        }
        if (!sendCmd("RNTO " + rel)) {
            emit error(tr("FTP upload completed but could not finalize remote file: %1").arg(partial));
            return;
        }
        const QString renameTo = readReply();
        if (!renameTo.startsWith("250")) {
            emit error(tr("FTP upload completed but could not finalize remote file: %1").arg(renameTo));
            return;
        }
        emit uploadFinished(localPath, remoteDir);
    }

    void doMakeDir(const QString &remoteDir, const QString &name)
    {
        if (!ensureConnected()) return;
        QString rel = remoteDir;
        if (!rel.endsWith('/')) rel += '/';
        rel += name;
        const QString reply = sendCmd("MKD " + rel) ? readReply() : QString();
        if (reply.startsWith("257"))
            emit opFinished();
        else
            emit error(tr("Cannot create remote folder: %1 (%2)").arg(rel, reply));
    }

    void doRemove(const QString &remotePath)
    {
        if (!ensureConnected()) return;
        // Try file delete first; if that fails, attempt as a directory.
        QString reply = sendCmd("DELE " + remotePath) ? readReply() : QString();
        if (reply.startsWith("250")) { emit opFinished(); return; }

        reply = sendCmd("RMD " + remotePath) ? readReply() : QString();
        if (reply.startsWith("250")) { emit opFinished(); return; }

        emit error(tr("Cannot delete: %1 (%2)").arg(remotePath, reply));
    }

    void doRename(const QString &remotePath, const QString &newName)
    {
        if (!ensureConnected()) return;
        QString parent = remotePath;
        if (parent.endsWith('/')) parent.chop(1);
        int idx = parent.lastIndexOf('/');
        parent = (idx <= 0) ? "/" : parent.left(idx);
        QString dest = parent;
        if (!dest.endsWith('/')) dest += '/';
        dest += newName;

        QString r1 = sendCmd("RNFR " + remotePath) ? readReply() : QString();
        if (!r1.startsWith("350")) {
            emit error(tr("Cannot rename (RNFR): %1").arg(r1));
            return;
        }
        QString r2 = sendCmd("RNTO " + dest) ? readReply() : QString();
        if (r2.startsWith("250"))
            emit opFinished();
        else
            emit error(tr("Cannot rename (RNTO): %1").arg(r2));
    }

signals:
    void listed(const QString &path, const QVector<CloudEntry> &entries);
    void error(const QString &msg);
    void downloadProgress(qint64 done, qint64 total);
    void downloadFinished(const QString &remotePath, const QString &localPath);
    void uploadProgress(const QString &localPath, qint64 done, qint64 total);
    void uploadFinished(const QString &localPath, const QString &remoteDir);
    void opFinished();
    void streamSize(const QString &path, qint64 size);
    void streamError(const QString &path, const QString &message);

private:
    bool interrupted() const
    {
        return m_stop.load() || (m_cancelled && m_cancelled());
    }

    std::unique_ptr<QTcpSocket> makeSocket(const QByteArray &session = {}) const
    {
        if (m_security == Security::Plain)
            return std::make_unique<QTcpSocket>();
        auto socket = std::make_unique<QSslSocket>();
        QSslConfiguration config = QSslConfiguration::defaultConfiguration();
        config.setSslOption(QSsl::SslOptionDisableSessionPersistence, false);
        // Some servers require TLS session reuse on the passive data channel.
        if (!session.isEmpty()) config.setSessionTicket(session);
        socket->setSslConfiguration(config);
        socket->setPeerVerifyName(m_host);
        socket->setPeerVerifyMode(QSslSocket::VerifyPeer);
        return socket;
    }

    bool waitForTls(QSslSocket &socket) const
    {
        // Do not ignore certificate errors or retry using plaintext.
        return !interrupted() && (socket.isEncrypted() || socket.waitForEncrypted(ConnectTimeout));
    }

    bool ensureConnected(QString *failure = nullptr)
    {
        if (m_ctrl && m_ctrl->state() == QAbstractSocket::ConnectedState)
            return !interrupted();
        auto fail = [&](const QString &message) {
            closeAll();
            if (failure) *failure = message;
            else emit error(message);
            return false;
        };
        if (m_host.isEmpty() || !validFtpLine(m_user) || !validFtpLine(m_pass) || interrupted())
            return fail(tr("Invalid FTP connection settings."));
        m_ctrl = makeSocket();
        m_ctrl->setReadBufferSize(ReadBufferSize);
        m_ctrl->connectToHost(m_host, static_cast<quint16>(m_port));
        if (m_ctrl->state() != QAbstractSocket::ConnectedState && !m_ctrl->waitForConnected(ConnectTimeout))
            return fail(tr("Cannot connect to FTP server %1:%2").arg(m_host).arg(m_port));

        if (m_security == Security::ImplicitTls) {
            auto &tls = static_cast<QSslSocket &>(*m_ctrl);
            tls.startClientEncryption();
            if (!waitForTls(tls)) return fail(tr("FTPS control-channel TLS failed: %1").arg(tls.errorString()));
        }
        QString greeting = readReply();
        if (greeting.startsWith("120 ")) greeting = readReply();
        if (!greeting.startsWith("220 ")) return fail(tr("The FTP server did not send a valid greeting."));
        if (m_security == Security::ExplicitTls) {
            if (!sendCmd("AUTH TLS") || !readReply().startsWith("234 "))
                return fail(tr("The FTP server refused AUTH TLS."));
            auto &tls = static_cast<QSslSocket &>(*m_ctrl);
            tls.startClientEncryption();
            if (!waitForTls(tls)) return fail(tr("FTPS control-channel TLS failed: %1").arg(tls.errorString()));
        }

        const QString user = m_user.isEmpty() ? QStringLiteral("anonymous") : m_user;
        const QString pass = m_user.isEmpty() && m_pass.isEmpty() ? QStringLiteral("anonymous@") : m_pass;
        QString reply = sendCmd(QStringLiteral("USER ") + user) ? readReply() : QString();
        if (reply.startsWith("331 "))
            reply = sendCmd(QStringLiteral("PASS ") + pass) ? readReply() : QString();
        if (!reply.startsWith("230 ")) return fail(tr("FTP login failed."));

        if (m_security != Security::Plain
            && (!sendCmd("PBSZ 0") || !readReply().startsWith("200 ")
                || !sendCmd("PROT P") || !readReply().startsWith("200 ")))
            return fail(tr("The FTPS server refused to encrypt the data channel."));
        if (!sendCmd("TYPE I") || !readReply().startsWith("200 "))
            return fail(tr("The FTP server refused binary mode."));
        return true;
    }

    bool flushWrites(QTcpSocket &socket) const
    {
        QElapsedTimer timer;
        timer.start();
        socket.flush();
        while (socket.bytesToWrite() > 0 && !interrupted() && timer.elapsed() < ConnectTimeout
               && socket.state() == QAbstractSocket::ConnectedState) {
            socket.waitForBytesWritten(PollInterval);
        }
        return socket.bytesToWrite() == 0 && !interrupted();
    }

    bool sendCmd(const QString &cmd)
    {
        if (!m_ctrl || !validFtpLine(cmd) || interrupted()) return false;
        const QByteArray line = cmd.toUtf8() + "\r\n";
        if (m_ctrl->write(line) == line.size() && flushWrites(*m_ctrl)) return true;
        m_ctrl->abort();
        return false;
    }

    // Consume exactly one FTP reply, retaining any following reply in the
    // socket buffer (e.g. 150 and 226 can arrive together for a small file).
    QString readReply()
    {
        if (!m_ctrl) return {};
        QByteArray code;
        QElapsedTimer timer;
        timer.start();
        while (!interrupted() && timer.elapsed() < ConnectTimeout) {
            if (!m_ctrl->canReadLine()) {
                if (m_ctrl->bytesAvailable() >= 65536 || m_ctrl->state() == QAbstractSocket::UnconnectedState)
                    break;
                m_ctrl->waitForReadyRead(PollInterval);
                continue;
            }
            const QByteArray line = m_ctrl->readLine(65536);
            if (!line.endsWith('\n')) break;
            if (line.size() < 4) continue;
            if (code.isEmpty()) {
                const auto isDigit = [](char ch) { return ch >= '0' && ch <= '9'; };
                if (!isDigit(line.at(0)) || !isDigit(line.at(1)) || !isDigit(line.at(2))) continue;
                if (line.at(3) == '-') code = line.left(3);
                else if (line.at(3) == ' ') return QString::fromUtf8(line).trimmed();
            } else if (line.startsWith(code + ' ')) {
                return QString::fromUtf8(line).trimmed();
            }
        }
        m_ctrl->abort();
        return {};
    }

    std::unique_ptr<QTcpSocket> openPassiveData()
    {
        if (!sendCmd("EPSV")) return {};
        const QString extended = readReply();
        if (extended.isEmpty()) return {};
        static const QRegularExpression epsv(QStringLiteral("\\(([^0-9])\\1\\1([0-9]+)\\1\\)"));
        const auto e = epsv.match(extended);
        int port = extended.startsWith("229 ") && e.hasMatch() ? e.captured(2).toInt() : 0;
        if (port <= 0 || port > 65535) {
            if (!sendCmd("PASV")) return {};
            const QString reply = readReply();
            static const QRegularExpression pasv(QStringLiteral("\\((?:[0-9]{1,3},){4}([0-9]{1,3}),([0-9]{1,3})\\)"));
            const auto p = pasv.match(reply);
            if (!reply.startsWith("227 ") || !p.hasMatch()) return {};
            const int high = p.captured(1).toInt(), low = p.captured(2).toInt();
            if (high > 255 || low > 255) return {};
            port = high * 256 + low;
        }
        if (port <= 0 || interrupted()) return {};
        const auto *tls = qobject_cast<const QSslSocket *>(m_ctrl.get());
        auto socket = makeSocket(tls ? tls->sslConfiguration().sessionTicket() : QByteArray{});
        socket->setReadBufferSize(ReadBufferSize);
        // PASV may advertise a private address behind NAT or an unrelated
        // host. Always connect the data socket to the control peer instead.
        const auto address = m_ctrl->peerAddress();
        socket->connectToHost(address.isNull() ? m_host : address.toString(), static_cast<quint16>(port));
        if (socket->state() != QAbstractSocket::ConnectedState && !socket->waitForConnected(ConnectTimeout))
            return {};
        return socket;
    }

    std::unique_ptr<QTcpSocket> beginTransfer(const QString &command, qint64 offset, QString &failure)
    {
        if (!validFtpLine(command)) {
            failure = tr("The FTP path contains invalid characters.");
            return {};
        }
        auto data = openPassiveData();
        if (!data) {
            failure = tr("Cannot open FTP data connection.");
            return {};
        }
        if (offset > 0 && (!sendCmd("REST " + QString::number(offset)) || !readReply().startsWith("350 "))) {
            failure = tr("The FTP server does not support seeking (REST).");
            return {};
        }
        if (!sendCmd(command)) {
            failure = tr("Cannot send the FTP transfer command.");
            return {};
        }
        auto *tls = qobject_cast<QSslSocket *>(data.get());
        if (tls) tls->startClientEncryption();
        const QString reply = readReply();
        if (!reply.startsWith("150 ") && !reply.startsWith("125 ")) {
            failure = tr("The FTP server refused the transfer (%1).").arg(reply.left(3));
            return {};
        }
        if (tls && !waitForTls(*tls)) {
            failure = tr("FTPS data-channel TLS failed: %1").arg(tls->errorString());
            m_ctrl->abort();
            return {};
        }
        return data;
    }

    QByteArray readChunk(QTcpSocket &socket, qint64 length, bool cancellable = false) const
    {
        QElapsedTimer timer;
        timer.start();
        while (!interrupted() && (!cancellable || !m_cancel.load())) {
            if (socket.bytesAvailable() > 0) return socket.read(length);
            if (socket.state() == QAbstractSocket::UnconnectedState || timer.elapsed() >= ConnectTimeout) break;
            socket.waitForReadyRead(PollInterval);
        }
        return {};
    }

    bool completeDownload(QTcpSocket &socket)
    {
        if (socket.state() != QAbstractSocket::UnconnectedState || interrupted()) {
            socket.abort();
            m_ctrl->abort();
            return false;
        }
        const QString reply = readReply();
        return reply.startsWith("226 ") || reply.startsWith("250 ");
    }

    void closeAll()
    {
        if (m_ctrl) m_ctrl->abort();
        m_ctrl.reset();
    }

    QString m_host;
    int m_port;
    QString m_user, m_pass;
    Security m_security;
    std::function<bool()> m_cancelled;
    std::unique_ptr<QTcpSocket> m_ctrl;
    QHash<QString, qint64> m_listedSizes;
    std::atomic_bool m_cancel { false };
    std::atomic_bool m_stop { false };
};

// ===========================================================================
//  FtpProvider — GUI-thread facade mirroring SftpProvider's worker split.
// ===========================================================================
FtpProvider::FtpProvider(QObject *parent) : CloudProvider(parent) {}

FtpProvider::Security FtpProvider::securityFromConfig(const QString &mode)
{
    if (mode == QStringLiteral("explicit-tls")) return Security::ExplicitTls;
    if (mode == QStringLiteral("implicit-tls")) return Security::ImplicitTls;
    return Security::Plain;
}

FtpProvider::~FtpProvider()
{
    if (m_thread) {
        m_worker->requestStop();
        m_thread->quit();
    }
}

void FtpProvider::ensureWorker()
{
    if (m_worker)
        return;
    // Let a pending socket connect/handshake unwind on its own thread when a
    // tab closes; deleting a QThread while that call is active is unsafe.
    m_thread = new QThread();
    m_worker = new FtpWorker(m_host, m_port, m_user, m_pass, m_security);
    m_worker->moveToThread(m_thread);
    connect(m_thread, &QThread::finished, m_worker, &QObject::deleteLater);
    connect(m_thread, &QThread::finished, m_thread, &QObject::deleteLater);

    connect(m_worker, &FtpWorker::listed, this, &FtpProvider::onWorkerListed);
    connect(m_worker, &FtpWorker::error, this, &FtpProvider::onWorkerError);
    connect(m_worker, &FtpWorker::downloadProgress, this, &FtpProvider::onWorkerDownloadProgress);
    connect(m_worker, &FtpWorker::downloadFinished, this, &FtpProvider::onWorkerDownloadFinished);
    connect(m_worker, &FtpWorker::uploadProgress, this, &FtpProvider::onWorkerUploadProgress);
    connect(m_worker, &FtpWorker::uploadFinished, this, &FtpProvider::onWorkerUploadFinished);
    connect(m_worker, &FtpWorker::opFinished, this, &FtpProvider::onWorkerOpFinished);
    connect(m_worker, &FtpWorker::streamSize, this, &FtpProvider::onWorkerStreamSize);
    connect(m_worker, &FtpWorker::streamError, this, &FtpProvider::streamFailed);

    m_thread->start();
}

void FtpProvider::list(const QString &path)
{
    ensureWorker();
    QMetaObject::invokeMethod(m_worker, "doList", Qt::QueuedConnection, Q_ARG(QString, path));
}

void FtpProvider::download(const QString &remotePath, const QString &localPath)
{
    ensureWorker();
    QMetaObject::invokeMethod(m_worker, "doDownload", Qt::QueuedConnection,
                              Q_ARG(QString, remotePath), Q_ARG(QString, localPath));
}

void FtpProvider::resolveStreamUrl(const QString &remotePath)
{
    if (!validFtpLine(remotePath)) {
        emit streamFailed(remotePath, tr("The FTP path contains invalid characters."));
        return;
    }
    ensureWorker();
    QMetaObject::invokeMethod(m_worker, "doResolveStreamSize", Qt::QueuedConnection, Q_ARG(QString, remotePath));
}

void FtpProvider::onWorkerStreamSize(const QString &remotePath, qint64 size)
{
    const auto url = StreamProxy::instance()->publishSource(QFileInfo(remotePath).fileName(), this, size,
        [host = m_host, port = m_port, user = m_user, pass = m_pass, security = m_security, remotePath]
        (const StreamProxy::StreamRequest &request) {
            if (request.head || request.length == 0) {
                if (request.response->begin()) request.response->finish();
                return;
            }
            QThreadPool::globalInstance()->start([host, port, user, pass, security, remotePath, request]() {
                FtpWorker session(host, port, user, pass, security,
                                  [response = request.response]() { return response->isCancelled(); });
                session.stream(remotePath, request);
            });
        });
    if (url.isEmpty())
        emit streamFailed(remotePath, tr("Cannot start the local FTP stream relay."));
    else
        emit streamUrlReady(remotePath, url);
}

void FtpProvider::upload(const QString &localPath, const QString &remoteDir)
{
    ensureWorker();
    QMetaObject::invokeMethod(m_worker, "doUpload", Qt::QueuedConnection,
                              Q_ARG(QString, localPath), Q_ARG(QString, remoteDir));
}

void FtpProvider::makeDir(const QString &remoteDir, const QString &name)
{
    ensureWorker();
    QMetaObject::invokeMethod(m_worker, "doMakeDir", Qt::QueuedConnection,
                              Q_ARG(QString, remoteDir), Q_ARG(QString, name));
}

void FtpProvider::remove(const QString &remotePath)
{
    ensureWorker();
    QMetaObject::invokeMethod(m_worker, "doRemove", Qt::QueuedConnection,
                              Q_ARG(QString, remotePath));
}

void FtpProvider::rename(const QString &remotePath, const QString &newName)
{
    ensureWorker();
    QMetaObject::invokeMethod(m_worker, "doRename", Qt::QueuedConnection,
                              Q_ARG(QString, remotePath), Q_ARG(QString, newName));
}

void FtpProvider::cancelTransfers()
{
    // The worker runs a blocking read/write loop; setting the atomic cancel
    // flag (thread-safe) makes that loop bail out on its next iteration.
    if (m_worker)
        m_worker->requestCancel();
}

void FtpProvider::onWorkerListed(const QString &path, const QVector<CloudEntry> &entries)
{ emit listed(path, entries); }

void FtpProvider::onWorkerError(const QString &msg)
{ emit errorOccurred(msg); }

void FtpProvider::onWorkerDownloadProgress(qint64 done, qint64 total)
{ emit downloadProgress(done, total); }

void FtpProvider::onWorkerDownloadFinished(const QString &remotePath, const QString &localPath)
{ emit downloadFinished(remotePath, localPath); }

void FtpProvider::onWorkerUploadProgress(const QString &localPath, qint64 done, qint64 total)
{ emit uploadProgress(localPath, done, total); }

void FtpProvider::onWorkerUploadFinished(const QString &localPath, const QString &remoteDir)
{ emit uploadFinished(localPath, remoteDir); }

void FtpProvider::onWorkerOpFinished()
{ emit operationFinished(); }

#include <ftpprovider.moc>

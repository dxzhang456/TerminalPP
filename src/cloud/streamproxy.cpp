#include "streamproxy.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QHostAddress>
#include <QMimeDatabase>
#include <QNetworkAccessManager>
#include <QNetworkProxy>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>
#include <QUrl>
#include <QUuid>

#include <condition_variable>
#include <mutex>

namespace {
constexpr qsizetype BufferLimit = 256 * 1024;
constexpr qsizetype HeaderLimit = 16 * 1024;
constexpr qint64 LeaseMs = 2 * 60 * 60 * 1000;

QByteArray responseHeader(int status, const QByteArray &reason)
{
    return "HTTP/1.1 " + QByteArray::number(status) + ' ' + reason
        + "\r\nConnection: close\r\n";
}

void sendEmpty(QTcpSocket *socket, int status, const QByteArray &reason,
               const QByteArray &extra = {})
{
    socket->write(responseHeader(status, reason) + extra + "Content-Length: 0\r\n\r\n");
    socket->disconnectFromHost();
}

bool readNumber(const QByteArray &text, qint64 &value)
{
    for (const char c : text) {
        if (c < '0' || c > '9')
            return false;
    }
    bool ok = false;
    value = text.toLongLong(&ok);
    return ok;
}

enum class RangeResult { Full, Partial, Unsatisfiable };

RangeResult parseRange(const QByteArray &header, qint64 size, qint64 &start, qint64 &length)
{
    start = 0;
    length = size;
    if (header.isEmpty() || !header.toLower().startsWith("bytes="))
        return RangeResult::Full;
    const QByteArray span = header.mid(6).trimmed();
    // A server may ignore a range request. Only single byte ranges are served.
    if (span.contains(','))
        return RangeResult::Full;
    const qsizetype dash = span.indexOf('-');
    if (dash < 0)
        return RangeResult::Unsatisfiable;
    const auto first = span.left(dash);
    const auto last = span.mid(dash + 1);
    qint64 from = 0;
    qint64 to = size - 1;
    if (first.isEmpty()) {
        qint64 suffix = 0;
        if (!readNumber(last, suffix) || suffix == 0 || size == 0)
            return RangeResult::Unsatisfiable;
        from = qMax(qint64(0), size - suffix);
    } else {
        if (!readNumber(first, from) || from >= size)
            return RangeResult::Unsatisfiable;
        if (!last.isEmpty() && !readNumber(last, to))
            return RangeResult::Unsatisfiable;
        to = qMin(to, size - 1);
        if (to < from)
            return RangeResult::Unsatisfiable;
    }
    start = from;
    length = to - from + 1;
    return RangeResult::Partial;
}

QByteArray sourceHeader(const QByteArray &type, qint64 size, qint64 start, qint64 length,
                        bool partial)
{
    QByteArray out = partial ? responseHeader(206, "Partial Content") : responseHeader(200, "OK");
    out += "Content-Type: " + type + "\r\nAccept-Ranges: bytes\r\n";
    out += "Content-Length: " + QByteArray::number(length) + "\r\n";
    if (partial) {
        out += "Content-Range: bytes " + QByteArray::number(start) + '-'
            + QByteArray::number(start + length - 1) + '/' + QByteArray::number(size) + "\r\n";
    }
    return out + "\r\n";
}

// The source writes into a bounded queue from a worker; only the GUI thread
// touches the HTTP socket. Both the queue and the socket write buffer are bounded.
class SocketStreamResponse final : public StreamResponse {
public:
    SocketStreamResponse(QTcpSocket *socket, QByteArray header)
        : m_socket(socket), m_header(std::move(header)) {}

    bool isCancelled() const override
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_cancelled;
    }

    bool begin() override
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_cancelled || m_finished)
            return false;
        m_started = true;
        return true;
    }

    bool write(const QByteArray &chunk) override
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        for (qsizetype offset = 0; offset < chunk.size();) {
            m_space.wait(lock, [this] {
                return m_cancelled || m_finished || m_buffer.size() < BufferLimit;
            });
            if (m_cancelled || m_finished || !m_started)
                return false;
            const qsizetype count = qMin(BufferLimit - m_buffer.size(), chunk.size() - offset);
            m_buffer.append(chunk.constData() + offset, count);
            offset += count;
        }
        return !m_cancelled;
    }

    void finish() override
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_finished = true;
        m_space.notify_all();
    }

    void fail() override { finish(); }

    void cancel()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_cancelled = true;
        m_space.notify_all();
    }

    void drain()
    {
        QByteArray bytes;
        bool sendHeader = false;
        bool finished = false;
        bool failedToStart = false;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_cancelled)
                return;
            if (m_started && !m_headerSent) {
                m_headerSent = true;
                sendHeader = true;
            }
            const qint64 capacity = BufferLimit - m_socket->bytesToWrite();
            if (capacity > 0 && !m_buffer.isEmpty()) {
                const qsizetype count = qMin<qsizetype>(capacity, m_buffer.size());
                if (count == m_buffer.size())
                    bytes.swap(m_buffer);
                else {
                    bytes = m_buffer.left(count);
                    m_buffer.remove(0, count);
                }
                m_space.notify_all();
            }
            finished = m_finished && m_buffer.isEmpty();
            failedToStart = finished && !m_started;
        }
        if (failedToStart) {
            cancel();
            sendEmpty(m_socket, 502, "Bad Gateway");
            return;
        }
        if (sendHeader)
            m_socket->write(m_header);
        if (!bytes.isEmpty())
            m_socket->write(bytes);
        if (finished) {
            cancel();
            m_socket->disconnectFromHost();
        }
    }

private:
    QTcpSocket *m_socket;
    QByteArray m_header;
    QByteArray m_buffer;
    mutable std::mutex m_mutex;
    std::condition_variable m_space;
    bool m_started = false;
    bool m_finished = false;
    bool m_cancelled = false;
    bool m_headerSent = false;
};
}

StreamProxy *StreamProxy::instance()
{
    static StreamProxy inst;
    return &inst;
}

StreamProxy::StreamProxy(QObject *parent)
    : QObject(parent), m_net(new QNetworkAccessManager(this))
{
    connect(QCoreApplication::instance(), &QCoreApplication::aboutToQuit, this, [this] {
        if (!m_server)
            return;
        m_server->close();
        const auto clients = m_server->findChildren<QTcpSocket *>(Qt::FindDirectChildrenOnly);
        for (auto *socket : clients)
            socket->abort();
    });
}

bool StreamProxy::ensureListening()
{
    if (!m_server) {
        m_server = new QTcpServer(this);
        m_server->setProxy(QNetworkProxy::NoProxy);
        connect(m_server, &QTcpServer::newConnection, this, &StreamProxy::onNewConnection);
    }
    return m_server->isListening() || m_server->listen(QHostAddress::LocalHost, 0);
}

QString StreamProxy::publish(const QString &upstreamUrl,
                             const QList<QPair<QByteArray, QByteArray>> &headers,
                             const QString &fileName)
{
    const QUrl url(upstreamUrl);
    if (!url.isValid() || url.host().isEmpty() ||
        (url.scheme() != "http" && url.scheme() != "https"))
        return {};
    Entry entry;
    entry.url = upstreamUrl;
    entry.headers = headers;
    return registerEntry(std::move(entry), fileName);
}

QString StreamProxy::publishSource(const QString &fileName, QObject *owner,
                                   qint64 sizeHint, StreamSource source)
{
    if (!owner || sizeHint < 0 || !source)
        return {};
    Entry entry;
    entry.owner = owner;
    entry.size = sizeHint;
    entry.source = std::move(source);
    return registerEntry(std::move(entry), fileName);
}

QString StreamProxy::registerEntry(Entry entry, const QString &fileName)
{
    if (!ensureListening())
        return {};
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    for (auto it = m_entries.begin(); it != m_entries.end();) {
        if (it->expires <= now || (it->source && !it->owner))
            it = m_entries.erase(it);
        else
            ++it;
    }
    if (m_entries.size() >= 256) {
        auto oldest = m_entries.begin();
        for (auto it = oldest; it != m_entries.end(); ++it) {
            if (it->expires < oldest->expires)
                oldest = it;
        }
        m_entries.erase(oldest);
    }
    const QString token = QUuid::createUuid().toString(QUuid::WithoutBraces);
    const QString name = fileName.isEmpty() ? QStringLiteral("stream") : fileName;
    entry.contentType = QMimeDatabase().mimeTypeForFile(name, QMimeDatabase::MatchExtension)
        .name().toLatin1();
    entry.expires = now + LeaseMs;
    m_entries.insert(token, std::move(entry));
    return QStringLiteral("http://127.0.0.1:%1/%2/%3").arg(m_server->serverPort())
        .arg(token, QString::fromUtf8(QUrl::toPercentEncoding(name)));
}

void StreamProxy::onNewConnection()
{
    while (m_server->hasPendingConnections()) {
        auto *sock = m_server->nextPendingConnection();
        sock->setReadBufferSize(HeaderLimit);
        auto *timeout = new QTimer(sock);
        timeout->setSingleShot(true);
        connect(timeout, &QTimer::timeout, sock, &QTcpSocket::abort);
        timeout->start(15000);
        connect(sock, &QTcpSocket::disconnected, sock, &QObject::deleteLater);
        connect(sock, &QTcpSocket::readyRead, sock,
                [this, sock, timeout, buffer = QByteArray(), handled = false]() mutable {
            if (handled) {
                sock->readAll();
                return;
            }
            buffer += sock->readAll();
            const qsizetype end = buffer.indexOf("\r\n\r\n");
            if (end < 0 && buffer.size() < HeaderLimit)
                return;
            handled = true;
            timeout->stop();
            if (end < 0 || end + 4 > HeaderLimit)
                sendEmpty(sock, 431, "Request Header Fields Too Large");
            else
                handleRequest(sock, buffer.left(end));
            buffer.clear();
        });
    }
}

void StreamProxy::handleRequest(QTcpSocket *sock, const QByteArray &requestData)
{
    const auto lines = requestData.split('\n');
    const auto requestLine = lines.first().trimmed().split(' ');
    if (requestLine.size() != 3 || !requestLine.at(1).startsWith('/')) {
        sendEmpty(sock, 400, "Bad Request");
        return;
    }
    const bool head = requestLine.first() == "HEAD";
    if (!head && requestLine.first() != "GET") {
        sendEmpty(sock, 405, "Method Not Allowed", "Allow: GET, HEAD\r\n");
        return;
    }

    const QByteArray path = requestLine.at(1);
    const QString token = QString::fromLatin1(path.mid(1, path.indexOf('/', 1) - 1));
    auto it = m_entries.find(token);
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (it == m_entries.end() || it->expires <= now || (it->source && !it->owner)) {
        if (it != m_entries.end())
            m_entries.erase(it);
        sendEmpty(sock, 404, "Not Found");
        return;
    }
    it->expires = now + LeaseMs;
    const Entry entry = *it;
    QByteArray range;
    if (!head) {
        for (qsizetype i = 1; i < lines.size(); ++i) {
            if (lines.at(i).toLower().startsWith("range:")) {
                range = lines.at(i).mid(6).trimmed();
                break;
            }
        }
    }
    if (!entry.source) {
        relayHttp(sock, entry, head, range);
        return;
    }

    qint64 start = 0;
    qint64 length = entry.size;
    const auto result = parseRange(range, entry.size, start, length);
    if (result == RangeResult::Unsatisfiable) {
        sendEmpty(sock, 416, "Range Not Satisfiable",
                  "Content-Range: bytes */" + QByteArray::number(entry.size) + "\r\n");
        return;
    }
    QByteArray header = sourceHeader(entry.contentType, entry.size, start, length,
                                     result == RangeResult::Partial);
    if (head || length == 0) {
        sock->write(header);
        sock->disconnectFromHost();
        return;
    }
    auto response = std::make_shared<SocketStreamResponse>(sock, std::move(header));
    auto *timer = new QTimer(sock);
    connect(timer, &QTimer::timeout, sock, [response] { response->drain(); });
    connect(sock, &QTcpSocket::bytesWritten, sock, [response] { response->drain(); });
    connect(sock, &QTcpSocket::disconnected, sock, [response, timer] {
        timer->stop();
        response->cancel();
    });
    // Destruction during application shutdown may skip disconnected().
    connect(sock, &QObject::destroyed, [response] { response->cancel(); });
    timer->start(10);
    entry.source({false, start, length, response});
}

void StreamProxy::relayHttp(QTcpSocket *sock, const Entry &entry, bool head,
                            const QByteArray &range)
{
    QNetworkRequest request{QUrl(entry.url)};
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                         QNetworkRequest::NoLessSafeRedirectPolicy);
    request.setTransferTimeout(30000);
    for (const auto &header : entry.headers)
        request.setRawHeader(header.first, header.second);
    request.setRawHeader("Accept-Encoding", "identity");
    // Some download links allow only GET. For HEAD, probe with a one-byte GET
    // and return the length of the complete object rather than the probe length.
    if (head)
        request.setRawHeader("Range", "bytes=0-0");
    else if (!range.isEmpty() && !range.contains(','))
        request.setRawHeader("Range", range);

    auto *reply = m_net->get(request);
    reply->setReadBufferSize(BufferLimit);
    struct State { bool headers = false; bool done = false; };
    auto state = std::make_shared<State>();
    auto stop = [reply, state] {
        if (state->done)
            return;
        state->done = true;
        if (reply->isRunning())
            reply->abort();
        reply->deleteLater();
    };
    const auto type = entry.contentType;
    auto pump = [sock, reply, state, stop, head, type] {
        if (state->done)
            return;
        if (!state->headers) {
            const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            // Qt follows redirects on this reply. Never forward a redirect
            // response or its headers to the player.
            if ((status == 0 || (status >= 300 && status < 400)) && !reply->isFinished())
                return;
            const auto contentRange = reply->rawHeader("Content-Range");
            if (head && status == 416 && contentRange.trimmed() == "bytes */0") {
                stop();
                sendEmpty(sock, 200, "OK", "Accept-Ranges: bytes\r\n");
                return;
            }
            if (status == 416 && !head) {
                stop();
                const QByteArray extra = contentRange.isEmpty()
                    ? QByteArray() : "Content-Range: " + contentRange + "\r\n";
                sendEmpty(sock, 416, "Range Not Satisfiable", extra);
                return;
            }
            auto contentType = reply->rawHeader("Content-Type");
            const auto mime = contentType.split(';').first().trimmed().toLower();
            if ((status != 200 && status != 206) || mime == "application/json" ||
                mime.endsWith("+json") || mime == "text/html" ||
                (status == 206 && !contentRange.startsWith("bytes "))) {
                qWarning("Stream relay rejected the upstream response (HTTP %d, network error %d)",
                         status, static_cast<int>(reply->error()));
                stop();
                sendEmpty(sock, 502, "Bad Gateway");
                return;
            }
            if (contentType.isEmpty() || mime == "application/octet-stream" ||
                mime == "binary/octet-stream")
                contentType = type;
            QByteArray headers = (status == 206 && !head)
                ? responseHeader(206, "Partial Content") : responseHeader(200, "OK");
            headers += "Content-Type: " + contentType + "\r\n";
            if (status == 206 || reply->rawHeader("Accept-Ranges").toLower() == "bytes")
                headers += "Accept-Ranges: bytes\r\n";
            if (status == 206 && !head)
                headers += "Content-Range: " + contentRange + "\r\n";
            auto length = reply->rawHeader("Content-Length");
            if (status == 206 && head)
                length = contentRange.mid(contentRange.lastIndexOf('/') + 1);
            qint64 n = 0;
            if (readNumber(length, n))
                headers += "Content-Length: " + length + "\r\n";
            state->headers = true;
            sock->write(headers + "\r\n");
            if (head) {
                stop();
                sock->disconnectFromHost();
                return;
            }
        }

        const qint64 capacity = BufferLimit - sock->bytesToWrite();
        if (capacity > 0 && reply->bytesAvailable() > 0)
            sock->write(reply->read(capacity));
        if (reply->isFinished() && reply->bytesAvailable() == 0) {
            stop();
            sock->disconnectFromHost();
        }
    };
    connect(reply, &QNetworkReply::metaDataChanged, sock, pump);
    connect(reply, &QNetworkReply::readyRead, sock, pump);
    connect(reply, &QNetworkReply::finished, sock, pump);
    connect(sock, &QTcpSocket::bytesWritten, reply, pump);
    connect(sock, &QTcpSocket::disconnected, reply, stop);
    connect(sock, &QObject::destroyed, reply, stop);
}

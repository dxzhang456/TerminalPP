#include "restproviders.h"

#include <QNetworkAccessManager>
#include <QNetworkRequest>
#include <QNetworkReply>
#include <QHttpMultiPart>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QUrl>
#include <QUrlQuery>
#include <QFile>
#include <QFileInfo>
#include <QDateTime>
#include <QXmlStreamReader>
#include <QCryptographicHash>
#include <QTimer>
#include <QDir>
#include <QSaveFile>
#include <QStandardPaths>
#include <memory>

// ===========================================================================
//  RestCloudBase
// ===========================================================================
RestCloudBase::RestCloudBase(QObject *parent)
    : CloudProvider(parent)
{
    m_net = new QNetworkAccessManager(this);
}

void RestCloudBase::trackReply(QNetworkReply *reply)
{
    if (reply)
        m_activeReplies.append(reply);
}

void RestCloudBase::untrackReply(QNetworkReply *reply)
{
    m_activeReplies.removeAll(reply);
    // Also drop any replies that have already been destroyed (QPointer == null).
    for (int i = m_activeReplies.size() - 1; i >= 0; --i)
        if (m_activeReplies[i].isNull())
            m_activeReplies.removeAt(i);
}

void RestCloudBase::cancelTransfers()
{
    // Abort every in-flight download/upload. abort() triggers each reply's
    // finished handler with an OperationCanceledError, which closes its file
    // and cleans up; the transfer manager has already marked the item Canceled.
    const auto replies = m_activeReplies;   // copy: abort() may mutate the list
    for (const QPointer<QNetworkReply> &r : replies) {
        if (!r.isNull() && r->isRunning())
            r->abort();
    }
    m_activeReplies.clear();
}

void RestCloudBase::downloadUrl(const QString &url, const QString &remotePath,
                                const QString &localPath,
                                const QList<QPair<QByteArray, QByteArray>> &headers)
{
    QNetworkRequest req((QUrl(url)));
    // Follow redirects automatically (Baidu dlink returns a 302).
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                     QNetworkRequest::NoLessSafeRedirectPolicy);
    for (const auto &h : headers)
        req.setRawHeader(h.first, h.second);
    if (!m_token.isEmpty() && headers.isEmpty())
        req.setRawHeader("Authorization", ("Bearer " + m_token).toUtf8());

    QNetworkReply *reply = m_net->get(req);
    trackReply(reply);
    auto *file = new QFile(localPath, reply);
    if (!file->open(QIODevice::WriteOnly)) {
        emit errorOccurred(tr("Cannot write local file: %1").arg(localPath));
        untrackReply(reply);
        reply->deleteLater();
        return;
    }
    connect(reply, &QNetworkReply::readyRead, this, [reply, file]() {
        file->write(reply->readAll());
    });
    connect(reply, &QNetworkReply::downloadProgress, this,
            [this](qint64 r, qint64 t) { emit downloadProgress(r, t); });
    connect(reply, &QNetworkReply::finished, this,
            [this, reply, file, remotePath, localPath]() {
        file->write(reply->readAll());
        file->flush();
        file->close();
        untrackReply(reply);
        if (reply->error() != QNetworkReply::NoError) {
            // A user Cancel aborts the reply (OperationCanceledError); remove
            // the partially-written local file and stay silent — the transfer
            // manager already marked the item Canceled.
            if (reply->error() == QNetworkReply::OperationCanceledError)
                QFile::remove(localPath);
            else
                emit errorOccurred(reply->errorString());
        } else {
            emit downloadFinished(remotePath, localPath);
        }
        reply->deleteLater();
    });
}

// PUT a local file to an absolute URL, streaming the file so large uploads do
// not buffer in memory. Reports uploadProgress()/uploadFinished()/errorOccurred.
void RestCloudBase::uploadPut(const QString &url, const QString &localPath,
                              const QString &remoteDir,
                              const QList<QPair<QByteArray, QByteArray>> &headers)
{
    auto *file = new QFile(localPath);
    if (!file->open(QIODevice::ReadOnly)) {
        emit errorOccurred(tr("Cannot read local file: %1").arg(localPath));
        delete file;
        return;
    }
    QNetworkRequest req((QUrl(url)));
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                     QNetworkRequest::NoLessSafeRedirectPolicy);
    req.setHeader(QNetworkRequest::ContentLengthHeader, file->size());
    for (const auto &h : headers)
        req.setRawHeader(h.first, h.second);
    if (!m_token.isEmpty() && headers.isEmpty())
        req.setRawHeader("Authorization", ("Bearer " + m_token).toUtf8());

    QNetworkReply *reply = m_net->put(req, file);
    trackReply(reply);
    file->setParent(reply);   // the file lives as long as the reply
    connect(reply, &QNetworkReply::uploadProgress, this,
            [this, localPath](qint64 sent, qint64 total) {
        emit uploadProgress(localPath, sent, total);
    });
    connect(reply, &QNetworkReply::finished, this,
            [this, reply, localPath, remoteDir]() {
        untrackReply(reply);
        if (reply->error() != QNetworkReply::NoError) {
            if (reply->error() != QNetworkReply::OperationCanceledError)
                emit errorOccurred(reply->errorString());
        } else {
            emit uploadFinished(localPath, remoteDir);
        }
        reply->deleteLater();
    });
}

// ===========================================================================
//  OneDrive — Microsoft Graph
//  List:   GET /me/drive/root/children  or  /me/drive/root:/{path}:/children
//  Content:GET .../content  (302 to a temporary URL)
// ===========================================================================
void OneDriveProvider::list(const QString &path)
{
    QString url;
    if (path.isEmpty() || path == "/" )
        url = "https://graph.microsoft.com/v1.0/me/drive/root/children";
    else
        url = QString("https://graph.microsoft.com/v1.0/me/drive/root:%1:/children")
                  .arg(path.startsWith('/') ? path : "/" + path);

    QNetworkRequest req((QUrl(url)));
    req.setRawHeader("Authorization", ("Bearer " + m_token).toUtf8());
    QNetworkReply *reply = m_net->get(req);
    connect(reply, &QNetworkReply::finished, this, [this, reply, path]() {
        if (reply->error() != QNetworkReply::NoError) {
            emit errorOccurred(reply->errorString());
            reply->deleteLater();
            return;
        }
        QJsonDocument doc = QJsonDocument::fromJson(reply->readAll());
        QVector<CloudEntry> out;
        for (const QJsonValue &v : doc.object().value("value").toArray()) {
            QJsonObject o = v.toObject();
            CloudEntry e;
            e.name = o.value("name").toString();
            e.isDir = o.contains("folder");
            e.size = o.value("size").toVariant().toLongLong();
            e.modified = QDateTime::fromString(
                o.value("lastModifiedDateTime").toString(), Qt::ISODate);
            QString base = (path.isEmpty() || path == "/") ? "" : path;
            e.path = base + "/" + e.name;
            out.push_back(e);
        }
        emit listed(path, out);
        reply->deleteLater();
    });
}

void OneDriveProvider::download(const QString &remotePath, const QString &localPath)
{
    QString url = QString("https://graph.microsoft.com/v1.0/me/drive/root:%1:/content")
                      .arg(remotePath.startsWith('/') ? remotePath : "/" + remotePath);
    downloadUrl(url, remotePath, localPath,
                {{ "Authorization", ("Bearer " + m_token).toUtf8() }});
}

void OneDriveProvider::resolveStreamUrl(const QString &remotePath)
{
    // Graph returns @microsoft.graph.downloadUrl (a short-lived direct URL).
    QString url = QString("https://graph.microsoft.com/v1.0/me/drive/root:%1")
                      .arg(remotePath.startsWith('/') ? remotePath : "/" + remotePath);
    QNetworkRequest req((QUrl(url)));
    req.setRawHeader("Authorization", ("Bearer " + m_token).toUtf8());
    QNetworkReply *reply = m_net->get(req);
    connect(reply, &QNetworkReply::finished, this, [this, reply, remotePath]() {
        if (reply->error() == QNetworkReply::NoError) {
            QJsonObject o = QJsonDocument::fromJson(reply->readAll()).object();
            QString u = o.value("@microsoft.graph.downloadUrl").toString();
            if (!u.isEmpty()) emit streamUrlReady(remotePath, u);
            else emit streamFailed(remotePath, tr("No stream URL available."));
        } else {
            emit streamFailed(remotePath, reply->errorString());
        }
        reply->deleteLater();
    });
}

void OneDriveProvider::upload(const QString &localPath, const QString &remoteDir)
{
    // PUT /me/drive/root:/{dir}/{name}:/content  (simple upload, < 250MB).
    const QString name = QFileInfo(localPath).fileName();
    QString dir = remoteDir;
    if (dir == "/" ) dir.clear();
    if (dir.startsWith('/')) dir = dir.mid(1);
    const QString remotePath = dir.isEmpty() ? ("/" + name) : ("/" + dir + "/" + name);
    const QString url =
        QString("https://graph.microsoft.com/v1.0/me/drive/root:%1:/content").arg(remotePath);
    uploadPut(url, localPath, remoteDir,
              {{ "Authorization", ("Bearer " + m_token).toUtf8() }});
}

void OneDriveProvider::makeDir(const QString &remoteDir, const QString &name)
{
    QString parent = remoteDir;
    QString url;
    if (parent.isEmpty() || parent == "/")
        url = "https://graph.microsoft.com/v1.0/me/drive/root/children";
    else
        url = QString("https://graph.microsoft.com/v1.0/me/drive/root:%1:/children")
                  .arg(parent.startsWith('/') ? parent : "/" + parent);
    QNetworkRequest req((QUrl(url)));
    req.setRawHeader("Authorization", ("Bearer " + m_token).toUtf8());
    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    QJsonObject body;
    body["name"] = name;
    body["folder"] = QJsonObject();
    body["@microsoft.graph.conflictBehavior"] = "rename";
    QNetworkReply *reply = m_net->post(req, QJsonDocument(body).toJson());
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        if (reply->error() != QNetworkReply::NoError) emit errorOccurred(reply->errorString());
        else emit operationFinished();
        reply->deleteLater();
    });
}

void OneDriveProvider::remove(const QString &remotePath)
{
    const QString p = remotePath.startsWith('/') ? remotePath : "/" + remotePath;
    QNetworkRequest req(QUrl(QString("https://graph.microsoft.com/v1.0/me/drive/root:%1").arg(p)));
    req.setRawHeader("Authorization", ("Bearer " + m_token).toUtf8());
    QNetworkReply *reply = m_net->deleteResource(req);
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        if (reply->error() != QNetworkReply::NoError) emit errorOccurred(reply->errorString());
        else emit operationFinished();
        reply->deleteLater();
    });
}

void OneDriveProvider::rename(const QString &remotePath, const QString &newName)
{
    const QString p = remotePath.startsWith('/') ? remotePath : "/" + remotePath;
    QNetworkRequest req(QUrl(QString("https://graph.microsoft.com/v1.0/me/drive/root:%1").arg(p)));
    req.setRawHeader("Authorization", ("Bearer " + m_token).toUtf8());
    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    QJsonObject body;
    body["name"] = newName;
    QNetworkReply *reply = m_net->sendCustomRequest(
        req, "PATCH", QJsonDocument(body).toJson());
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        if (reply->error() != QNetworkReply::NoError) emit errorOccurred(reply->errorString());
        else emit operationFinished();
        reply->deleteLater();
    });
}

// ===========================================================================
//  Google Drive — Drive v3 (folders addressed by id)
// ===========================================================================
void GoogleDriveProvider::list(const QString &folderId)
{
    QUrl url("https://www.googleapis.com/drive/v3/files");
    QUrlQuery q;
    q.addQueryItem("q", QString("'%1' in parents and trashed=false")
                            .arg(folderId.isEmpty() ? "root" : folderId));
    q.addQueryItem("fields", "files(id,name,mimeType,size,modifiedTime)");
    q.addQueryItem("pageSize", "1000");
    url.setQuery(q);

    QNetworkRequest req(url);
    req.setRawHeader("Authorization", ("Bearer " + m_token).toUtf8());
    QNetworkReply *reply = m_net->get(req);
    connect(reply, &QNetworkReply::finished, this, [this, reply, folderId]() {
        if (reply->error() != QNetworkReply::NoError) {
            emit errorOccurred(reply->errorString());
            reply->deleteLater();
            return;
        }
        QJsonDocument doc = QJsonDocument::fromJson(reply->readAll());
        QVector<CloudEntry> out;
        for (const QJsonValue &v : doc.object().value("files").toArray()) {
            QJsonObject o = v.toObject();
            CloudEntry e;
            e.name = o.value("name").toString();
            e.path = o.value("id").toString();   // id is the "path" for Drive
            e.isDir = o.value("mimeType").toString()
                          == "application/vnd.google-apps.folder";
            e.size = o.value("size").toVariant().toLongLong();
            e.modified = QDateTime::fromString(
                o.value("modifiedTime").toString(), Qt::ISODate);
            out.push_back(e);
        }
        emit listed(folderId, out);
        reply->deleteLater();
    });
}

void GoogleDriveProvider::download(const QString &fileId, const QString &localPath)
{
    QString url = QString("https://www.googleapis.com/drive/v3/files/%1?alt=media")
                      .arg(fileId);
    downloadUrl(url, fileId, localPath,
                {{ "Authorization", ("Bearer " + m_token).toUtf8() }});
}

void GoogleDriveProvider::resolveStreamUrl(const QString &fileId)
{
    // The media endpoint only works with an Authorization header. Players
    // cannot send one, so the caller routes this URL through the local
    // StreamProxy, which injects streamHeaders() on every request.
    emit streamUrlReady(fileId,
        QString("https://www.googleapis.com/drive/v3/files/%1?alt=media").arg(fileId));
}

void GoogleDriveProvider::upload(const QString &localPath, const QString &remoteDir)
{
    // Drive multipart upload: a JSON metadata part + the file bytes. The parent
    // folder id comes in via remoteDir (Drive addresses folders by id).
    const QString name = QFileInfo(localPath).fileName();
    auto *file = new QFile(localPath);
    if (!file->open(QIODevice::ReadOnly)) {
        emit errorOccurred(tr("Cannot read local file: %1").arg(localPath));
        delete file;
        return;
    }
    QJsonObject meta;
    meta["name"] = name;
    if (!remoteDir.isEmpty() && remoteDir != "root")
        meta["parents"] = QJsonArray{ remoteDir };

    auto *body = new QHttpMultiPart(QHttpMultiPart::RelatedType);
    QHttpPart metadata;
    metadata.setHeader(QNetworkRequest::ContentTypeHeader,
                       QVariant("application/json; charset=UTF-8"));
    metadata.setBody(QJsonDocument(meta).toJson(QJsonDocument::Compact));
    body->append(metadata);
    QHttpPart media;
    media.setHeader(QNetworkRequest::ContentTypeHeader,
                    QVariant("application/octet-stream"));
    media.setBodyDevice(file);
    file->setParent(body);
    body->append(media);

    QNetworkRequest req(QUrl("https://www.googleapis.com/upload/drive/v3/files?uploadType=multipart"));
    req.setRawHeader("Authorization", ("Bearer " + m_token).toUtf8());
    QNetworkReply *reply = m_net->post(req, body);
    body->setParent(reply);
    trackReply(reply);
    connect(reply, &QNetworkReply::uploadProgress, this,
            [this, localPath](qint64 s, qint64 t) { emit uploadProgress(localPath, s, t); });
    connect(reply, &QNetworkReply::finished, this, [this, reply, localPath, remoteDir]() {
        untrackReply(reply);
        if (reply->error() != QNetworkReply::NoError) emit errorOccurred(reply->errorString());
        else emit uploadFinished(localPath, remoteDir);
        reply->deleteLater();
    });
}

void GoogleDriveProvider::makeDir(const QString &remoteDir, const QString &name)
{
    QNetworkRequest req(QUrl("https://www.googleapis.com/drive/v3/files"));
    req.setRawHeader("Authorization", ("Bearer " + m_token).toUtf8());
    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    QJsonObject body;
    body["name"] = name;
    body["mimeType"] = "application/vnd.google-apps.folder";
    if (!remoteDir.isEmpty() && remoteDir != "root")
        body["parents"] = QJsonArray{ remoteDir };
    QNetworkReply *reply = m_net->post(req, QJsonDocument(body).toJson());
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        if (reply->error() != QNetworkReply::NoError) emit errorOccurred(reply->errorString());
        else emit operationFinished();
        reply->deleteLater();
    });
}

void GoogleDriveProvider::remove(const QString &remotePath)
{
    // Drive "delete" is permanent; use trash update instead (safer default)
    // would require an extra call, so we issue a real delete as requested.
    QNetworkRequest req(QUrl(QString("https://www.googleapis.com/drive/v3/files/%1").arg(remotePath)));
    req.setRawHeader("Authorization", ("Bearer " + m_token).toUtf8());
    QNetworkReply *reply = m_net->deleteResource(req);
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        if (reply->error() != QNetworkReply::NoError) emit errorOccurred(reply->errorString());
        else emit operationFinished();
        reply->deleteLater();
    });
}

void GoogleDriveProvider::rename(const QString &remotePath, const QString &newName)
{
    QNetworkRequest req(QUrl(QString("https://www.googleapis.com/drive/v3/files/%1").arg(remotePath)));
    req.setRawHeader("Authorization", ("Bearer " + m_token).toUtf8());
    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    QJsonObject body;
    body["name"] = newName;
    QNetworkReply *reply = m_net->sendCustomRequest(
        req, "PATCH", QJsonDocument(body).toJson());
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        if (reply->error() != QNetworkReply::NoError) emit errorOccurred(reply->errorString());
        else emit operationFinished();
        reply->deleteLater();
    });
}

// ===========================================================================
//  Dropbox — v2 RPC endpoints
// ===========================================================================
void DropboxProvider::list(const QString &path)
{
    QNetworkRequest req(QUrl("https://api.dropboxapi.com/2/files/list_folder"));
    req.setRawHeader("Authorization", ("Bearer " + m_token).toUtf8());
    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    QJsonObject body;
    body["path"] = (path == "/" ? "" : path);
    body["recursive"] = false;
    QNetworkReply *reply = m_net->post(req, QJsonDocument(body).toJson());
    connect(reply, &QNetworkReply::finished, this, [this, reply, path]() {
        if (reply->error() != QNetworkReply::NoError) {
            emit errorOccurred(reply->errorString());
            reply->deleteLater();
            return;
        }
        QJsonDocument doc = QJsonDocument::fromJson(reply->readAll());
        QVector<CloudEntry> out;
        for (const QJsonValue &v : doc.object().value("entries").toArray()) {
            QJsonObject o = v.toObject();
            CloudEntry e;
            e.name = o.value("name").toString();
            e.path = o.value("path_display").toString();
            e.isDir = o.value(".tag").toString() == "folder";
            e.size = o.value("size").toVariant().toLongLong();
            e.modified = QDateTime::fromString(
                o.value("server_modified").toString(), Qt::ISODate);
            out.push_back(e);
        }
        emit listed(path, out);
        reply->deleteLater();
    });
}

void DropboxProvider::download(const QString &remotePath, const QString &localPath)
{
    QNetworkRequest req(QUrl("https://content.dropboxapi.com/2/files/download"));
    req.setRawHeader("Authorization", ("Bearer " + m_token).toUtf8());
    QJsonObject arg; arg["path"] = remotePath;
    req.setRawHeader("Dropbox-API-Arg", QJsonDocument(arg).toJson(QJsonDocument::Compact));

    QNetworkReply *reply = m_net->post(req, QByteArray());
    auto *file = new QFile(localPath, reply);
    if (!file->open(QIODevice::WriteOnly)) {
        emit errorOccurred(tr("Cannot write local file: %1").arg(localPath));
        reply->deleteLater();
        return;
    }
    connect(reply, &QNetworkReply::readyRead, this, [reply, file]() { file->write(reply->readAll()); });
    connect(reply, &QNetworkReply::downloadProgress, this,
            [this](qint64 r, qint64 t) { emit downloadProgress(r, t); });
    connect(reply, &QNetworkReply::finished, this,
            [this, reply, file, remotePath, localPath]() {
        file->write(reply->readAll()); file->flush(); file->close();
        if (reply->error() != QNetworkReply::NoError) emit errorOccurred(reply->errorString());
        else emit downloadFinished(remotePath, localPath);
        reply->deleteLater();
    });
}

void DropboxProvider::resolveStreamUrl(const QString &remotePath)
{
    QNetworkRequest req(QUrl("https://api.dropboxapi.com/2/files/get_temporary_link"));
    req.setRawHeader("Authorization", ("Bearer " + m_token).toUtf8());
    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    QJsonObject body; body["path"] = remotePath;
    QNetworkReply *reply = m_net->post(req, QJsonDocument(body).toJson());
    connect(reply, &QNetworkReply::finished, this, [this, reply, remotePath]() {
        if (reply->error() == QNetworkReply::NoError) {
            QJsonObject o = QJsonDocument::fromJson(reply->readAll()).object();
            QString u = o.value("link").toString();
            if (!u.isEmpty()) emit streamUrlReady(remotePath, u);
            else emit streamFailed(remotePath, tr("No stream URL available."));
        } else emit streamFailed(remotePath, reply->errorString());
        reply->deleteLater();
    });
}

void DropboxProvider::upload(const QString &localPath, const QString &remoteDir)
{
    const QString name = QFileInfo(localPath).fileName();
    QString dir = remoteDir;
    if (dir == "/") dir.clear();
    const QString remotePath = dir.isEmpty() ? ("/" + name)
                                             : (dir.endsWith('/') ? dir + name : dir + "/" + name);
    auto *file = new QFile(localPath);
    if (!file->open(QIODevice::ReadOnly)) {
        emit errorOccurred(tr("Cannot read local file: %1").arg(localPath));
        delete file;
        return;
    }
    QNetworkRequest req(QUrl("https://content.dropboxapi.com/2/files/upload"));
    req.setRawHeader("Authorization", ("Bearer " + m_token).toUtf8());
    QJsonObject arg;
    arg["path"] = remotePath;
    arg["mode"] = "overwrite";
    arg["mute"] = true;
    req.setRawHeader("Dropbox-API-Arg", QJsonDocument(arg).toJson(QJsonDocument::Compact));
    req.setRawHeader("Content-Type", "application/octet-stream");
    req.setHeader(QNetworkRequest::ContentLengthHeader, file->size());
    QNetworkReply *reply = m_net->post(req, file);
    file->setParent(reply);
    connect(reply, &QNetworkReply::uploadProgress, this,
            [this, localPath](qint64 s, qint64 t) { emit uploadProgress(localPath, s, t); });
    connect(reply, &QNetworkReply::finished, this, [this, reply, localPath, remoteDir]() {
        if (reply->error() != QNetworkReply::NoError) emit errorOccurred(reply->errorString());
        else emit uploadFinished(localPath, remoteDir);
        reply->deleteLater();
    });
}

void DropboxProvider::makeDir(const QString &remoteDir, const QString &name)
{
    QString dir = remoteDir;
    if (dir == "/") dir.clear();
    const QString path = dir.isEmpty() ? ("/" + name)
                                       : (dir.endsWith('/') ? dir + name : dir + "/" + name);
    QNetworkRequest req(QUrl("https://api.dropboxapi.com/2/files/create_folder_v2"));
    req.setRawHeader("Authorization", ("Bearer " + m_token).toUtf8());
    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    QJsonObject body; body["path"] = path;
    QNetworkReply *reply = m_net->post(req, QJsonDocument(body).toJson());
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        if (reply->error() != QNetworkReply::NoError) emit errorOccurred(reply->errorString());
        else emit operationFinished();
        reply->deleteLater();
    });
}

void DropboxProvider::remove(const QString &remotePath)
{
    QNetworkRequest req(QUrl("https://api.dropboxapi.com/2/files/delete_v2"));
    req.setRawHeader("Authorization", ("Bearer " + m_token).toUtf8());
    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    QJsonObject body; body["path"] = remotePath;
    QNetworkReply *reply = m_net->post(req, QJsonDocument(body).toJson());
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        if (reply->error() != QNetworkReply::NoError) emit errorOccurred(reply->errorString());
        else emit operationFinished();
        reply->deleteLater();
    });
}

void DropboxProvider::rename(const QString &remotePath, const QString &newName)
{
    // Move the file within its own parent folder, giving it a new name.
    QString parent = remotePath;
    int idx = parent.lastIndexOf('/');
    parent = (idx <= 0) ? "" : parent.left(idx);
    const QString newPath = parent + "/" + newName;

    QNetworkRequest req(QUrl("https://api.dropboxapi.com/2/files/move_v2"));
    req.setRawHeader("Authorization", ("Bearer " + m_token).toUtf8());
    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    QJsonObject body;
    body["from_path"] = remotePath;
    body["to_path"] = newPath;
    QNetworkReply *reply = m_net->post(req, QJsonDocument(body).toJson());
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        if (reply->error() != QNetworkReply::NoError) emit errorOccurred(reply->errorString());
        else emit operationFinished();
        reply->deleteLater();
    });
}

// ===========================================================================
//  Baidu Pan — PCS/OpenAPI (access_token as query param)
// ===========================================================================
void BaiduPanProvider::list(const QString &path)
{
    QUrl url("https://pan.baidu.com/rest/2.0/xpan/file");
    QUrlQuery q;
    q.addQueryItem("method", "list");
    q.addQueryItem("access_token", m_token);
    q.addQueryItem("dir", path.isEmpty() ? "/" : path);
    q.addQueryItem("web", "1");
    url.setQuery(q);
    QNetworkReply *reply = m_net->get(QNetworkRequest(url));
    connect(reply, &QNetworkReply::finished, this, [this, reply, path]() {
        if (reply->error() != QNetworkReply::NoError) {
            emit errorOccurred(reply->errorString());
            reply->deleteLater();
            return;
        }
        QJsonDocument doc = QJsonDocument::fromJson(reply->readAll());
        QVector<CloudEntry> out;
        for (const QJsonValue &v : doc.object().value("list").toArray()) {
            QJsonObject o = v.toObject();
            CloudEntry e;
            e.name = o.value("server_filename").toString();
            e.path = o.value("path").toString();
            e.isDir = o.value("isdir").toInt() == 1;
            e.size = o.value("size").toVariant().toLongLong();
            e.modified = QDateTime::fromSecsSinceEpoch(
                o.value("server_mtime").toVariant().toLongLong());
            e.fsId = QString::number(o.value("fs_id").toVariant().toLongLong());
            if (!e.isDir)
                m_fsIdByPath.insert(e.path, e.fsId);   // cache for dlink resolution
            out.push_back(e);
        }
        emit listed(path, out);
        reply->deleteLater();
    });
}

// Look up a single file's fs_id by its path and cache it.
//
// Baidu has no "metadata by path" call that returns an fs_id directly, so we
// list the file's parent directory (which does return fs_id for every entry)
// and cache every file we see. This is what makes a download immediately after
// an upload work: the freshly created file is not in the cache yet, and this
// silently repopulates it instead of failing with "fs_id unknown".
void BaiduPanProvider::fetchFsIdByPath(const QString &remotePath,
                                       std::function<void(bool)> done)
{
    // Parent directory of remotePath ("/a/b/c.txt" -> "/a/b").
    QString dir = remotePath;
    const int slash = dir.lastIndexOf('/');
    dir = (slash > 0) ? dir.left(slash) : QStringLiteral("/");

    QUrl url("https://pan.baidu.com/rest/2.0/xpan/file");
    QUrlQuery q;
    q.addQueryItem("method", "list");
    q.addQueryItem("access_token", m_token);
    q.addQueryItem("dir", dir);
    q.addQueryItem("web", "1");
    url.setQuery(q);

    QNetworkReply *reply = m_net->get(QNetworkRequest(url));
    connect(reply, &QNetworkReply::finished, this,
            [this, reply, remotePath, done]() {
        bool found = false;
        if (reply->error() == QNetworkReply::NoError) {
            // The file name we are looking for, used as a fallback match when
            // the full paths differ only by normalisation (duplicated or
            // missing slashes, which Baidu rewrites server-side).
            QString wantName = remotePath;
            const int ws = wantName.lastIndexOf('/');
            if (ws >= 0)
                wantName = wantName.mid(ws + 1);

            const QJsonDocument doc = QJsonDocument::fromJson(reply->readAll());
            for (const QJsonValue &v : doc.object().value("list").toArray()) {
                const QJsonObject o = v.toObject();
                if (o.value("isdir").toInt() == 1)
                    continue;
                const QString p = o.value("path").toString();
                const QString id =
                    QString::number(o.value("fs_id").toVariant().toLongLong());
                if (p.isEmpty() || id.isEmpty())
                    continue;
                m_fsIdByPath.insert(p, id);         // refresh the whole folder
                if (p == remotePath) {
                    found = true;
                } else if (!found
                           && o.value("server_filename").toString() == wantName) {
                    // Same file, different path spelling: register it under the
                    // path the caller actually asked for so the retry hits.
                    m_fsIdByPath.insert(remotePath, id);
                    found = true;
                }
            }
        }
        reply->deleteLater();
        done(found);
    });
}

// Resolve the temporary dlink for a file via the xpan filemetas API, then
// call onDlink with the final, token-appended URL.
void BaiduPanProvider::resolveDlink(const QString &remotePath,
                                    std::function<void(const QString &)> onDlink,
                                    std::function<void(const QString &)> onError,
                                    int retriesLeft)
{
    const QString fsId = m_fsIdByPath.value(remotePath);
    if (fsId.isEmpty()) {
        // Not cached — typically a file that was just uploaded in this session.
        // Re-list its parent folder to recover the fs_id, then retry, instead
        // of asking the user to refresh manually.
        if (retriesLeft > 0) {
            fetchFsIdByPath(remotePath, [this, remotePath, onDlink, onError, retriesLeft](bool ok) {
                if (ok) {
                    resolveDlink(remotePath, onDlink, onError, retriesLeft - 1);
                } else {
                    // Baidu commits an upload asynchronously, so the file can
                    // still be missing from the listing for a moment. Retry
                    // once more after a short delay before giving up.
                    if (retriesLeft > 1) {
                        QTimer::singleShot(1200, this,
                            [this, remotePath, onDlink, onError, retriesLeft]() {
                                resolveDlink(remotePath, onDlink, onError, retriesLeft - 1);
                            });
                    } else {
                        onError(
                            tr("Baidu Pan: could not resolve the download link for "
                               "\"%1\" (fs_id not found). The file may still be "
                               "finalising on the server — refresh the folder and "
                               "try again.").arg(remotePath));
                    }
                }
            });
            return;
        }
        onError(tr("Baidu Pan: fs_id unknown for this file; "
                              "re-open the folder and try again."));
        return;
    }
    QUrl url("https://pan.baidu.com/rest/2.0/xpan/multimedia");
    QUrlQuery q;
    q.addQueryItem("method", "filemetas");
    q.addQueryItem("access_token", m_token);
    q.addQueryItem("fsids", "[" + fsId + "]");
    q.addQueryItem("dlink", "1");
    url.setQuery(q);
    QNetworkReply *reply = m_net->get(QNetworkRequest(url));
    connect(reply, &QNetworkReply::finished, this, [this, reply, onDlink, onError]() {
        if (reply->error() != QNetworkReply::NoError) {
            onError(tr("Baidu Pan: download link request failed (HTTP %1, network error %2).")
                        .arg(reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt())
                        .arg(reply->error()));
            reply->deleteLater();
            return;
        }
        QJsonObject o = QJsonDocument::fromJson(reply->readAll()).object();
        QString dlink;
        const QJsonArray list = o.value("list").toArray();
        if (!list.isEmpty())
            dlink = list.first().toObject().value("dlink").toString();
        reply->deleteLater();
        if (dlink.isEmpty()) {
            onError(tr("Baidu Pan: no download link (dlink) returned (errno=%1). "
                "Configure your Baidu app token with the download scope: in the "
                "Baidu developer console enable the \"netdisk\" (download) "
                "permission and re-authorize so the access_token is issued with "
                "scope=basic,netdisk.").arg(o.value("errno").toInt()));
            return;
        }
        // The dlink itself needs the access_token appended to be fetchable.
        QUrl d(dlink);
        QUrlQuery dq(d);
        if (!dq.hasQueryItem("access_token"))
            dq.addQueryItem("access_token", m_token);
        d.setQuery(dq);
        onDlink(d.toString(QUrl::FullyEncoded));
    });
}

void BaiduPanProvider::download(const QString &remotePath, const QString &localPath)
{
    resolveDlink(remotePath, [this, remotePath, localPath](const QString &url) {
        // Baidu requires a desktop/browser User-Agent for dlink downloads.
        downloadUrl(url, remotePath, localPath,
                    {{ "User-Agent", "pan.baidu.com" }});
    }, [this](const QString &message) { emit errorOccurred(message); });
}

void BaiduPanProvider::resolveStreamUrl(const QString &remotePath)
{
    // Hand the resolved dlink to the caller. The dlink is NOT directly usable
    // by a browser/player: Baidu rejects any request whose User-Agent is not
    // "pan.baidu.com" with error_code 31326 ("user is not authorized").
    // The caller therefore republishes this URL through the local StreamProxy,
    // which injects streamHeaders() (the required User-Agent) upstream.
    resolveDlink(remotePath, [this, remotePath](const QString &url) {
        emit streamUrlReady(remotePath, url);
    }, [this, remotePath](const QString &message) { emit streamFailed(remotePath, message); });
}

// ---------------------------------------------------------------------------
//  Chunked, resumable upload.
//
//  Baidu rejects a request whose body exceeds the per-part limit (4 MB for a
//  regular account, 16/32 MB for members) and routinely drops a request that
//  stays open for minutes. Posting a whole large file as a single partseq=0
//  therefore always dies part-way — that is the "upload keeps disconnecting"
//  symptom. The supported flow is:
//
//      precreate(block_list of every part)  -> uploadid
//      superfile2(partseq=i) for each missing part
//      create(uploadid, block_list)
//
//  Every part is retried on its own (exponential backoff), so a dropped
//  connection costs one 4 MB part instead of the whole file. The uploadid plus
//  the finished part indexes are persisted under AppData/baidu_uploads, so an
//  interrupted upload resumes where it stopped — including after a restart.
// ---------------------------------------------------------------------------
namespace {
constexpr qint64 kBaiduPartSize     = 4 * 1024 * 1024;   // per-part cap (regular account)
constexpr int    kBaiduPartTries    = 6;                 // retry budget per part
constexpr int    kBaiduMetaTries    = 3;                 // retry budget for precreate/create
constexpr int    kBaiduMetaTimeout  = 30000;             // ms, metadata requests
constexpr int    kBaiduPartTimeout  = 300000;            // ms, one 4 MB part on a slow uplink

qint64 baiduPartLength(qint64 size, qint64 partSize, int index)
{
    if (size <= 0)
        return 0;
    return qMin(partSize, size - qint64(index) * partSize);
}
} // namespace

struct BaiduPanProvider::UploadJob
{
    QString localPath;
    QString remoteDir;
    QString remotePath;

    qint64  size = 0;
    qint64  partSize = kBaiduPartSize;
    QVector<QByteArray> partMd5;   // md5 of every part, in order
    QVector<bool>       partDone;  // part already accepted by the server
    QByteArray signature;          // hash of partMd5; validates a resume file

    QString uploadId;
    qint64  bytesDone = 0;         // bytes of the parts that are done

    int  partTries = 0;
    int  metaTries = 0;
    bool restarted = false;        // precreate re-issued after an expired uploadid
    bool finished  = false;        // terminal signal already emitted
    int  cancelSeq = 0;            // m_cancelSeq when this job started
};

QString BaiduPanProvider::resumeFilePath(const std::shared_ptr<UploadJob> &job) const
{
    const QString dir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)
                        + QStringLiteral("/baidu_uploads");
    QDir().mkpath(dir);
    const QString key = QCryptographicHash::hash(
        (job->remotePath + QLatin1Char('|') + QString::number(job->size)
         + QLatin1Char('|') + QString::fromLatin1(job->signature.toHex())).toUtf8(),
        QCryptographicHash::Md5).toHex();
    return dir + QLatin1Char('/') + key + QStringLiteral(".json");
}

void BaiduPanProvider::saveResume(const std::shared_ptr<UploadJob> &job) const
{
    if (job->uploadId.isEmpty())
        return;
    QJsonArray done;
    for (int i = 0; i < job->partDone.size(); ++i)
        if (job->partDone[i])
            done.append(i);
    if (done.isEmpty())
        return;                     // nothing worth resuming yet

    QJsonObject o;
    o["version"]    = 1;
    o["remotePath"] = job->remotePath;
    o["localPath"]  = job->localPath;
    o["size"]       = job->size;
    o["partSize"]   = job->partSize;
    o["signature"]  = QString::fromLatin1(job->signature.toHex());
    o["uploadId"]   = job->uploadId;
    o["done"]       = done;

    QSaveFile f(resumeFilePath(job));
    if (!f.open(QIODevice::WriteOnly))
        return;
    f.write(QJsonDocument(o).toJson(QJsonDocument::Compact));
    f.commit();
}

bool BaiduPanProvider::loadResume(const std::shared_ptr<UploadJob> &job) const
{
    QFile f(resumeFilePath(job));
    if (!f.open(QIODevice::ReadOnly))
        return false;
    const QJsonObject o = QJsonDocument::fromJson(f.readAll()).object();
    // The saved session is only valid for this exact content and destination.
    if (o.value("remotePath").toString() != job->remotePath
        || o.value("size").toVariant().toLongLong() != job->size
        || o.value("partSize").toVariant().toLongLong() != job->partSize
        || o.value("signature").toString() != QString::fromLatin1(job->signature.toHex()))
        return false;
    const QString uploadId = o.value("uploadId").toString();
    if (uploadId.isEmpty())
        return false;

    job->uploadId = uploadId;
    for (const QJsonValue &v : o.value("done").toArray()) {
        const int i = v.toInt(-1);
        if (i < 0 || i >= job->partDone.size() || job->partDone[i])
            continue;
        job->partDone[i] = true;
        job->bytesDone += baiduPartLength(job->size, job->partSize, i);
    }
    return true;
}

void BaiduPanProvider::clearResume(const std::shared_ptr<UploadJob> &job) const
{
    QFile::remove(resumeFilePath(job));
}

void BaiduPanProvider::cancelTransfers()
{
    // Invalidates every running job's snapshot: the aborted replies then stay
    // silent instead of being mistaken for a failed part and retried.
    ++m_cancelSeq;
    RestCloudBase::cancelTransfers();
}

void BaiduPanProvider::upload(const QString &localPath, const QString &remoteDir)
{
    auto job = std::make_shared<UploadJob>();
    job->localPath = localPath;
    job->remoteDir = remoteDir;
    job->cancelSeq = m_cancelSeq;

    QString dir = remoteDir.isEmpty() ? QStringLiteral("/") : remoteDir;
    if (!dir.endsWith('/'))
        dir += '/';
    job->remotePath = dir + QFileInfo(localPath).fileName();
    // Collapse any accidental double slashes (e.g. root "/" + "/folder/file"
    // produced "//folder/file"), which Baidu's xpan API rejects as an invalid
    // path and reports via an empty uploadid at precreate.
    while (job->remotePath.contains("//"))
        job->remotePath.replace("//", "/");

    QFile f(localPath);
    if (!f.open(QIODevice::ReadOnly)) {
        emit errorOccurred(tr("Cannot read local file: %1").arg(localPath));
        return;
    }
    job->size = f.size();

    // Hash every part up front: precreate needs the md5 of *each* part, not of
    // the whole file. A single whole-file md5 makes Baidu expect one giant
    // part, so create() later fails (or the file lands corrupted).
    QCryptographicHash signature(QCryptographicHash::Md5);
    if (job->size <= 0) {
        const QByteArray emptyMd5 =
            QCryptographicHash::hash(QByteArray(), QCryptographicHash::Md5).toHex();
        job->partMd5.append(emptyMd5);
        signature.addData(emptyMd5);
    }
    qint64 left = job->size;
    while (left > 0) {
        const qint64 want = qMin(job->partSize, left);
        QByteArray part;
        while (part.size() < int(want)) {
            const QByteArray more = f.read(want - part.size());
            if (more.isEmpty())
                break;
            part.append(more);
        }
        if (part.size() != int(want)) {
            emit errorOccurred(tr("Cannot read local file: %1").arg(localPath));
            return;
        }
        const QByteArray md5 =
            QCryptographicHash::hash(part, QCryptographicHash::Md5).toHex();
        job->partMd5.append(md5);
        signature.addData(md5);
        left -= want;
    }
    f.close();
    job->signature = signature.result();
    job->partDone = QVector<bool>(job->partMd5.size(), false);

    emit uploadProgress(localPath, 0, job->size);

    // Continue an upload that was interrupted earlier (same file, same target,
    // same content) instead of re-sending everything from part 0.
    if (loadResume(job))
        uploadNextPart(job);
    else
        precreateUpload(job);
}

void BaiduPanProvider::precreateUpload(const std::shared_ptr<UploadJob> &job)
{
    if (job->cancelSeq != m_cancelSeq || job->finished)
        return;

    QUrl url("https://pan.baidu.com/rest/2.0/xpan/file");
    QUrlQuery q;
    q.addQueryItem("method", "precreate");
    q.addQueryItem("access_token", m_token);
    url.setQuery(q);

    QJsonArray blocks;
    for (const QByteArray &md5 : job->partMd5)
        blocks.append(QString::fromLatin1(md5));

    QUrlQuery form;
    form.addQueryItem("path", job->remotePath);
    form.addQueryItem("size", QString::number(job->size));
    form.addQueryItem("isdir", "0");
    form.addQueryItem("autoinit", "1");
    form.addQueryItem("rtype", "3");
    form.addQueryItem("block_list",
        QString::fromUtf8(QJsonDocument(blocks).toJson(QJsonDocument::Compact)));

    QNetworkRequest req(url);
    req.setHeader(QNetworkRequest::ContentTypeHeader,
                  "application/x-www-form-urlencoded");
    req.setTransferTimeout(kBaiduMetaTimeout);
    QNetworkReply *reply = m_net->post(req, form.toString(QUrl::FullyEncoded).toUtf8());
    trackReply(reply);
    connect(reply, &QNetworkReply::finished, this, [this, reply, job]() {
        untrackReply(reply);
        const auto netError   = reply->error();
        const QString netText = reply->errorString();
        const int http = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QJsonObject o = QJsonDocument::fromJson(reply->readAll()).object();
        reply->deleteLater();

        if (netError == QNetworkReply::OperationCanceledError && m_cancelSeq != job->cancelSeq)
            return;                 // user cancel: keep the resume file, stay silent
        if (job->finished)
            return;

        if (netError != QNetworkReply::NoError) {
            if (job->metaTries < kBaiduMetaTries) {
                ++job->metaTries;
                QTimer::singleShot(1500 * job->metaTries, this,
                                   [this, job]() { precreateUpload(job); });
                return;
            }
            finishUpload(job, tr("Baidu Pan upload precreate failed: %1 (HTTP %2).")
                                  .arg(netText).arg(http));
            return;
        }

        const QString uploadId = o.value("uploadid").toString();
        if (uploadId.isEmpty()) {
            const int errno_ = o.value("errno").toInt(0);
            // return_type == 2: the identical file already exists server-side
            // (rapid upload), so the "upload" is complete without any bytes.
            if (errno_ == 0 && o.value("return_type").toInt() == 2) {
                finishUpload(job, QString());
                return;
            }
            // Common errnos: -6 invalid token / missing "netdisk" scope,
            // 111 expired token, 2 parameter error, 31034 rate limited.
            finishUpload(job, tr("Baidu Pan upload precreate failed (errno=%1). "
                                 "Check that the access_token has the \"netdisk\" scope "
                                 "and that the target folder exists.").arg(errno_));
            return;
        }

        job->uploadId  = uploadId;
        job->metaTries = 0;

        // Parts the server already holds (rapid-upload) need no transfer.
        for (const QJsonValue &v : o.value("block_list").toArray()) {
            const QString md5 = v.toString().toLower();
            for (int i = 0; i < job->partMd5.size(); ++i) {
                if (!job->partDone[i] && QString::fromLatin1(job->partMd5[i]) == md5) {
                    job->partDone[i] = true;
                    job->bytesDone += baiduPartLength(job->size, job->partSize, i);
                    break;
                }
            }
        }
        saveResume(job);
        emit uploadProgress(job->localPath, job->bytesDone, job->size);
        uploadNextPart(job);
    });
}

void BaiduPanProvider::uploadNextPart(const std::shared_ptr<UploadJob> &job)
{
    if (job->cancelSeq != m_cancelSeq || job->finished)
        return;

    int index = -1;
    for (int i = 0; i < job->partDone.size(); ++i) {
        if (!job->partDone[i]) {
            index = i;
            break;
        }
    }
    if (index < 0) {                // every part is in: commit the file
        createUpload(job);
        return;
    }

    const qint64 len = baiduPartLength(job->size, job->partSize, index);
    if (len <= 0) {                 // empty file: nothing to send
        job->partDone[index] = true;
        saveResume(job);
        createUpload(job);
        return;
    }

    QFile f(job->localPath);
    if (!f.open(QIODevice::ReadOnly)) {
        finishUpload(job, tr("Cannot read local file: %1").arg(job->localPath));
        return;
    }
    f.seek(qint64(index) * job->partSize);
    QByteArray data;
    while (data.size() < int(len)) {
        const QByteArray more = f.read(len - data.size());
        if (more.isEmpty())
            break;
        data.append(more);
    }
    f.close();
    if (data.size() != int(len)) {
        finishUpload(job, tr("Local file changed while uploading: %1").arg(job->localPath));
        return;
    }

    QUrl url("https://d.pcs.baidu.com/rest/2.0/pcs/superfile2");
    QUrlQuery sq;
    sq.addQueryItem("method", "upload");
    sq.addQueryItem("access_token", m_token);
    sq.addQueryItem("type", "tmpfile");
    sq.addQueryItem("path", job->remotePath);
    sq.addQueryItem("uploadid", job->uploadId);
    sq.addQueryItem("partseq", QString::number(index));
    url.setQuery(sq);

    QNetworkRequest req(url);
    req.setRawHeader("User-Agent", "pan.baidu.com");
    req.setTransferTimeout(kBaiduPartTimeout);

    // One part per request (<= 4 MB), so nothing huge ever goes over the wire
    // in a single short-lived connection.
    auto *body = new QHttpMultiPart(QHttpMultiPart::FormDataType);
    QHttpPart filePart;
    filePart.setHeader(QNetworkRequest::ContentDispositionHeader,
                       QVariant("form-data; name=\"file\"; filename=\"file\""));
    filePart.setHeader(QNetworkRequest::ContentTypeHeader,
                       QVariant("application/octet-stream"));
    filePart.setBody(data);
    body->append(filePart);

    QNetworkReply *reply = m_net->post(req, body);
    body->setParent(reply);
    trackReply(reply);

    const qint64 base = job->bytesDone;
    connect(reply, &QNetworkReply::uploadProgress, this,
            [this, job, base, len](qint64 sent, qint64) {
        // Real progress: finished parts + bytes of the part in flight.
        emit uploadProgress(job->localPath, base + qMin(sent, len), job->size);
    });
    connect(reply, &QNetworkReply::finished, this, [this, reply, job, index, len]() {
        untrackReply(reply);
        const auto netError   = reply->error();
        const QString netText = reply->errorString();
        const int http = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QByteArray raw = reply->readAll();
        reply->deleteLater();

        if (netError == QNetworkReply::OperationCanceledError && m_cancelSeq != job->cancelSeq)
            return;                 // user cancel: resume file already saved
        if (job->finished)
            return;

        const QJsonDocument doc = QJsonDocument::fromJson(raw);
        const QJsonObject o = doc.object();
        const int errno_    = o.value("errno").toInt(0);
        const int errorCode = o.value("error_code").toInt(0);
        // Reject HTML/plain-text error pages too: an empty body or a JSON
        // object are the only shapes a successful part upload returns.
        const bool bodyOk = raw.trimmed().isEmpty() || doc.isObject();
        const bool ok = (netError == QNetworkReply::NoError) && http == 200
                        && bodyOk && errno_ == 0 && errorCode == 0;
        if (ok) {
            job->partDone[index] = true;
            job->bytesDone += len;
            job->partTries = 0;
            saveResume(job);
            emit uploadProgress(job->localPath, job->bytesDone, job->size);
            uploadNextPart(job);
            return;
        }

        // An expired/invalid uploadid cannot be resumed part-by-part: drop the
        // saved session and open a fresh one, once.
        const bool uploadIdInvalid = (errno_ == 2 || errno_ == -6 || errno_ == 110
                                      || errorCode == 31066 || errorCode == 31024);
        if (uploadIdInvalid && !job->restarted) {
            job->restarted = true;
            job->uploadId.clear();
            job->bytesDone = 0;
            job->partTries = 0;
            for (int i = 0; i < job->partDone.size(); ++i)
                job->partDone[i] = false;
            clearResume(job);
            precreateUpload(job);
            return;
        }

        if (job->partTries < kBaiduPartTries) {
            const int delayMs = 1000 << qMin(job->partTries, 4);   // 1s .. 16s
            ++job->partTries;
            QTimer::singleShot(delayMs, this, [this, job]() { uploadNextPart(job); });
            return;
        }
        finishUpload(job, tr("Baidu Pan upload failed at part %1/%2 after %3 retries "
                             "(HTTP %4, errno %5, %6).")
                              .arg(index + 1)
                              .arg(job->partMd5.size())
                              .arg(kBaiduPartTries)
                              .arg(http)
                              .arg(errno_ != 0 ? errno_ : errorCode)
                              .arg(netError == QNetworkReply::NoError
                                       ? tr("server rejected the part") : netText));
    });
}

void BaiduPanProvider::createUpload(const std::shared_ptr<UploadJob> &job)
{
    if (job->cancelSeq != m_cancelSeq || job->finished)
        return;

    QUrl url("https://pan.baidu.com/rest/2.0/xpan/file");
    QUrlQuery q;
    q.addQueryItem("method", "create");
    q.addQueryItem("access_token", m_token);
    url.setQuery(q);

    QJsonArray blocks;
    for (const QByteArray &md5 : job->partMd5)
        blocks.append(QString::fromLatin1(md5));

    QUrlQuery form;
    form.addQueryItem("path", job->remotePath);
    form.addQueryItem("size", QString::number(job->size));
    form.addQueryItem("isdir", "0");
    form.addQueryItem("rtype", "3");
    form.addQueryItem("uploadid", job->uploadId);
    form.addQueryItem("block_list",
        QString::fromUtf8(QJsonDocument(blocks).toJson(QJsonDocument::Compact)));

    QNetworkRequest req(url);
    req.setHeader(QNetworkRequest::ContentTypeHeader,
                  "application/x-www-form-urlencoded");
    req.setTransferTimeout(kBaiduMetaTimeout);
    QNetworkReply *reply = m_net->post(req, form.toString(QUrl::FullyEncoded).toUtf8());
    trackReply(reply);
    connect(reply, &QNetworkReply::finished, this, [this, reply, job]() {
        untrackReply(reply);
        const auto netError   = reply->error();
        const QString netText = reply->errorString();
        const QJsonObject o = QJsonDocument::fromJson(reply->readAll()).object();
        reply->deleteLater();

        if (netError == QNetworkReply::OperationCanceledError && m_cancelSeq != job->cancelSeq)
            return;
        if (job->finished)
            return;

        const int errno_ = o.value("errno").toInt(0);
        if (netError != QNetworkReply::NoError || errno_ != 0) {
            if (job->metaTries < kBaiduMetaTries) {
                ++job->metaTries;
                QTimer::singleShot(1500 * job->metaTries, this,
                                   [this, job]() { createUpload(job); });
                return;
            }
            finishUpload(job, tr("Baidu Pan create failed (errno=%1%2).")
                                  .arg(errno_)
                                  .arg(netError == QNetworkReply::NoError
                                           ? QString() : ", " + netText));
            return;
        }

        // Cache the new file's fs_id straight from the create response so an
        // immediate download works without first refreshing the folder.
        const qint64 newFsId = o.value("fs_id").toVariant().toLongLong();
        if (newFsId != 0) {
            const QString p = o.value("path").toString().isEmpty()
                                  ? job->remotePath : o.value("path").toString();
            m_fsIdByPath.insert(p, QString::number(newFsId));
        }
        finishUpload(job, QString());
    });
}

void BaiduPanProvider::finishUpload(const std::shared_ptr<UploadJob> &job, const QString &error)
{
    if (job->finished)
        return;
    job->finished = true;
    if (error.isEmpty()) {
        clearResume(job);
        emit uploadProgress(job->localPath, job->size, job->size);
        emit uploadFinished(job->localPath, job->remoteDir);
    } else {
        // The resume file is kept on purpose: pressing Retry in the Transfers
        // panel continues from the finished parts instead of starting over.
        emit errorOccurred(error);
    }
}

void BaiduPanProvider::makeDir(const QString &remoteDir, const QString &name)
{
    QString dir = remoteDir.isEmpty() ? "/" : remoteDir;
    if (!dir.endsWith('/')) dir += '/';
    const QString path = dir + name;

    QUrl url("https://pan.baidu.com/rest/2.0/xpan/file");
    QUrlQuery q;
    q.addQueryItem("method", "create");
    q.addQueryItem("access_token", m_token);
    url.setQuery(q);

    QUrlQuery form;
    form.addQueryItem("path", path);
    form.addQueryItem("isdir", "1");
    form.addQueryItem("rtype", "0");

    QNetworkRequest req(url);
    req.setHeader(QNetworkRequest::ContentTypeHeader,
                  "application/x-www-form-urlencoded");
    QNetworkReply *reply = m_net->post(req, form.toString(QUrl::FullyEncoded).toUtf8());
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        if (reply->error() != QNetworkReply::NoError) emit errorOccurred(reply->errorString());
        else emit operationFinished();
        reply->deleteLater();
    });
}

void BaiduPanProvider::remove(const QString &remotePath)
{
    QUrl url("https://pan.baidu.com/rest/2.0/xpan/file");
    QUrlQuery q;
    q.addQueryItem("method", "filemanager");
    q.addQueryItem("access_token", m_token);
    q.addQueryItem("opera", "delete");
    url.setQuery(q);

    QUrlQuery form;
    form.addQueryItem("async", "0");
    form.addQueryItem("filelist", QString("[\"%1\"]").arg(remotePath));

    QNetworkRequest req(url);
    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/x-www-form-urlencoded");
    QNetworkReply *reply = m_net->post(req, form.toString(QUrl::FullyEncoded).toUtf8());
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        if (reply->error() != QNetworkReply::NoError) emit errorOccurred(reply->errorString());
        else emit operationFinished();
        reply->deleteLater();
    });
}

void BaiduPanProvider::rename(const QString &remotePath, const QString &newName)
{
    QUrl url("https://pan.baidu.com/rest/2.0/xpan/file");
    QUrlQuery q;
    q.addQueryItem("method", "filemanager");
    q.addQueryItem("access_token", m_token);
    q.addQueryItem("opera", "rename");
    url.setQuery(q);

    QJsonObject item;
    item["path"] = remotePath;
    item["newname"] = newName;
    QJsonArray arr; arr.append(item);

    QUrlQuery form;
    form.addQueryItem("async", "0");
    form.addQueryItem("filelist",
        QString::fromUtf8(QJsonDocument(arr).toJson(QJsonDocument::Compact)));

    QNetworkRequest req(url);
    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/x-www-form-urlencoded");
    QNetworkReply *reply = m_net->post(req, form.toString(QUrl::FullyEncoded).toUtf8());
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        if (reply->error() != QNetworkReply::NoError) emit errorOccurred(reply->errorString());
        else emit operationFinished();
        reply->deleteLater();
    });
}

// ===========================================================================
//  WebDAV — PROPFIND for listing, GET for download
// ===========================================================================
QByteArray WebDavProvider::basicAuthHeader() const
{
    QByteArray cred = (m_user + ":" + m_pass).toUtf8().toBase64();
    return "Basic " + cred;
}

QString WebDavProvider::absUrl(const QString &path) const
{
    QString base = m_base;
    if (base.endsWith('/')) base.chop(1);
    QString p = path;
    if (!p.startsWith('/')) p = "/" + p;
    return base + p;
}

void WebDavProvider::list(const QString &path)
{
    QNetworkRequest req((QUrl(absUrl(path.isEmpty() ? "/" : path))));
    req.setRawHeader("Authorization", basicAuthHeader());
    req.setRawHeader("Depth", "1");
    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/xml");

    const QByteArray body =
        "<?xml version=\"1.0\"?><d:propfind xmlns:d=\"DAV:\"><d:prop>"
        "<d:displayname/><d:getcontentlength/><d:getlastmodified/>"
        "<d:resourcetype/></d:prop></d:propfind>";
    QNetworkReply *reply = m_net->sendCustomRequest(req, "PROPFIND", body);
    connect(reply, &QNetworkReply::finished, this, [this, reply, path]() {
        if (reply->error() != QNetworkReply::NoError) {
            emit errorOccurred(reply->errorString());
            reply->deleteLater();
            return;
        }
        QVector<CloudEntry> out;
        QXmlStreamReader xml(reply->readAll());
        CloudEntry cur; bool inResp = false; QString href;
        while (!xml.atEnd()) {
            xml.readNext();
            if (xml.isStartElement()) {
                const QString n = xml.name().toString();
                if (n == "response") { inResp = true; cur = CloudEntry(); href.clear(); }
                else if (inResp && n == "href") href = xml.readElementText();
                else if (inResp && n == "displayname") cur.name = xml.readElementText();
                else if (inResp && n == "getcontentlength") cur.size = xml.readElementText().toLongLong();
                else if (inResp && n == "getlastmodified")
                    cur.modified = QDateTime::fromString(xml.readElementText(), Qt::RFC2822Date);
                else if (inResp && n == "collection") cur.isDir = true;
            } else if (xml.isEndElement() && xml.name().toString() == "response") {
                // Derive path from href; skip the folder itself.
                QString decoded = QUrl::fromPercentEncoding(href.toUtf8());
                if (cur.name.isEmpty())
                    cur.name = decoded.section('/', -2, cur.isDir ? -2 : -1,
                                               QString::SectionSkipEmpty);
                QString rel = decoded;
                int davIdx = rel.indexOf(QUrl(m_base).path());
                if (davIdx >= 0) rel = rel.mid(davIdx + QUrl(m_base).path().length());
                cur.path = rel.isEmpty() ? "/" : rel;
                // Skip the container entry (same path as requested).
                QString reqPath = path.isEmpty() ? "/" : path;
                if (cur.path != reqPath && !cur.name.isEmpty())
                    out.push_back(cur);
                inResp = false;
            }
        }
        emit listed(path, out);
        reply->deleteLater();
    });
}

void WebDavProvider::download(const QString &remotePath, const QString &localPath)
{
    downloadUrl(absUrl(remotePath), remotePath, localPath,
                {{ "Authorization", basicAuthHeader() }});
}

void WebDavProvider::resolveStreamUrl(const QString &remotePath)
{
    // WebDAV GET with embedded credentials works for many players.
    QUrl u(absUrl(remotePath));
    u.setUserName(m_user);
    u.setPassword(m_pass);
    emit streamUrlReady(remotePath, u.toString(QUrl::FullyEncoded));
}

void WebDavProvider::upload(const QString &localPath, const QString &remoteDir)
{
    const QString name = QFileInfo(localPath).fileName();
    QString dir = remoteDir;
    if (dir.isEmpty()) dir = "/";
    if (!dir.endsWith('/')) dir += '/';
    uploadPut(absUrl(dir + name), localPath, remoteDir,
              {{ "Authorization", basicAuthHeader() }});
}

void WebDavProvider::makeDir(const QString &remoteDir, const QString &name)
{
    QString dir = remoteDir;
    if (dir.isEmpty()) dir = "/";
    if (!dir.endsWith('/')) dir += '/';
    QNetworkRequest req((QUrl(absUrl(dir + name))));
    req.setRawHeader("Authorization", basicAuthHeader());
    QNetworkReply *reply = m_net->sendCustomRequest(req, "MKCOL");
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        if (reply->error() != QNetworkReply::NoError) emit errorOccurred(reply->errorString());
        else emit operationFinished();
        reply->deleteLater();
    });
}

void WebDavProvider::remove(const QString &remotePath)
{
    QNetworkRequest req((QUrl(absUrl(remotePath))));
    req.setRawHeader("Authorization", basicAuthHeader());
    QNetworkReply *reply = m_net->sendCustomRequest(req, "DELETE");
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        if (reply->error() != QNetworkReply::NoError) emit errorOccurred(reply->errorString());
        else emit operationFinished();
        reply->deleteLater();
    });
}

void WebDavProvider::rename(const QString &remotePath, const QString &newName)
{
    // WebDAV rename = MOVE within the same parent folder.
    QString parent = remotePath;
    if (parent.endsWith('/')) parent.chop(1);
    int idx = parent.lastIndexOf('/');
    parent = (idx <= 0) ? "/" : parent.left(idx + 1);
    const QString destUrl = absUrl(parent + newName);

    QNetworkRequest req((QUrl(absUrl(remotePath))));
    req.setRawHeader("Authorization", basicAuthHeader());
    req.setRawHeader("Destination", destUrl.toUtf8());
    req.setRawHeader("Overwrite", "F");
    QNetworkReply *reply = m_net->sendCustomRequest(req, "MOVE");
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        if (reply->error() != QNetworkReply::NoError) emit errorOccurred(reply->errorString());
        else emit operationFinished();
        reply->deleteLater();
    });
}

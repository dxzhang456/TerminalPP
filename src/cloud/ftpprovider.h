#ifndef FTPPROVIDER_H
#define FTPPROVIDER_H

#include "cloudprovider.h"
#include <QString>

// FTP and FTPS use the Qt TCP/TLS sockets, with an independent passive data
// channel for each transfer. The control and data channels both use TLS in
// either FTPS mode.
//
// All work happens on a dedicated worker thread (FtpWorker) that owns the
// control connection and opens a fresh PASV data connection for every
// transfer/listing, mirroring the SshSession/SshWorker and
// SftpProvider/SftpWorker split so the GUI thread never blocks.
class FtpProvider : public CloudProvider
{
    Q_OBJECT
public:
    enum class Security { Plain, ExplicitTls, ImplicitTls };
    static Security securityFromConfig(const QString &mode);
    static int defaultPort(Security mode) { return mode == Security::ImplicitTls ? 990 : 21; }

    explicit FtpProvider(QObject *parent = nullptr);
    ~FtpProvider() override;

    void setEndpoint(const QString &host, int port, const QString &user,
                     const QString &pass, Security security = Security::Plain) {
        m_host = host;
        m_port = port > 0 && port <= 65535 ? port : defaultPort(security);
        m_user = user;
        m_pass = pass;
        m_security = security;
    }

    QString providerName() const override {
        return m_security == Security::Plain ? QStringLiteral("FTP") : QStringLiteral("FTPS");
    }
    QString rootPath() const override { return QStringLiteral("/"); }

    void list(const QString &path) override;
    void download(const QString &remotePath, const QString &localPath) override;
    void resolveStreamUrl(const QString &remotePath) override;
    void upload(const QString &localPath, const QString &remoteDir) override;
    void makeDir(const QString &remoteDir, const QString &name) override;
    void remove(const QString &remotePath) override;
    void rename(const QString &remotePath, const QString &newName) override;
    // Signal the worker to abort an in-flight download/upload immediately.
    void cancelTransfers() override;

private slots:
    void onWorkerListed(const QString &path, const QVector<CloudEntry> &entries);
    void onWorkerError(const QString &msg);
    void onWorkerDownloadProgress(qint64 done, qint64 total);
    void onWorkerDownloadFinished(const QString &remotePath, const QString &localPath);
    void onWorkerUploadProgress(const QString &localPath, qint64 done, qint64 total);
    void onWorkerUploadFinished(const QString &localPath, const QString &remoteDir);
    void onWorkerOpFinished();
    void onWorkerStreamSize(const QString &remotePath, qint64 size);

private:
    void ensureWorker();

    QString m_host, m_user, m_pass;
    int m_port = 21;
    Security m_security = Security::Plain;

    class FtpWorker *m_worker = nullptr;
    class QThread *m_thread = nullptr;
};

#endif // FTPPROVIDER_H

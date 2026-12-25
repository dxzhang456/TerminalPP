#include "baiduqrlogin.h"
#include "core/i18n.h"

#include <QDateTime>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QTimer>
#include <QUrlQuery>

static QString TRq(const char *s) { return I18n::instance()->tr(QString::fromUtf8(s)); }

namespace {
const char *kQrCodeEndpoint  = "https://openapi.baidu.com/oauth/2.0/qrcode";
const char *kTokenEndpoint   = "https://openapi.baidu.com/oauth/2.0/token";
} // namespace

BaiduQrLogin::BaiduQrLogin(QObject *parent)
    : QObject(parent),
      m_net(new QNetworkAccessManager(this)),
      m_pollTimer(new QTimer(this))
{
    m_pollTimer->setSingleShot(true);
    connect(m_pollTimer, &QTimer::timeout, this, &BaiduQrLogin::pollToken);
}

void BaiduQrLogin::start(const QString &clientId, const QString &clientSecret)
{
    cancel();
    m_clientId = clientId.trimmed();
    m_clientSecret = clientSecret.trimmed();
    if (m_clientId.isEmpty()) {
        emit failed(TRq("Baidu API Key (Client ID) is empty."));
        return;
    }
    emit statusChanged(TRq("Requesting QR code from Baidu..."));
    requestQrCode();
}

void BaiduQrLogin::cancel()
{
    stop();
    m_deviceCode.clear();
    m_userCode.clear();
    m_verificationUrl.clear();
    m_expiresAt = 0;
}

void BaiduQrLogin::stop()
{
    m_pollTimer->stop();
    if (m_pending) {
        m_pending->abort();
        m_pending->deleteLater();
        m_pending = nullptr;
    }
}

// ---------------------------------------------------------------------------
// Step 1: device/QR code
// ---------------------------------------------------------------------------
void BaiduQrLogin::requestQrCode()
{
    QUrl url(QString::fromLatin1(kQrCodeEndpoint));
    QUrlQuery q;
    q.addQueryItem(QStringLiteral("response_type"), QStringLiteral("code"));
    q.addQueryItem(QStringLiteral("client_id"), m_clientId);
    // "netdisk" is the scope that actually grants file listing and dload links.
    q.addQueryItem(QStringLiteral("scope"), QStringLiteral("basic,netdisk"));
    q.addQueryItem(QStringLiteral("redirect_uri"), QStringLiteral("oob"));
    url.setQuery(q);

    QNetworkRequest req(url);
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                     QNetworkRequest::NoLessSafeRedirectPolicy);
    QNetworkReply *reply = m_net->get(req);
    m_pending = reply;
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        reply->deleteLater();
        if (m_pending == reply)
            m_pending = nullptr;
        const QByteArray body = reply->readAll();
        if (reply->error() != QNetworkReply::NoError && body.isEmpty()) {
            emit failed(TRq("Cannot reach Baidu: %1").arg(reply->errorString()));
            return;
        }

        const QJsonObject o = QJsonDocument::fromJson(body).object();
        m_deviceCode = o.value(QStringLiteral("device_code")).toString();
        m_userCode = o.value(QStringLiteral("user_code")).toString();
        m_verificationUrl = o.value(QStringLiteral("verification_url")).toString();
        const QString qrUrl = o.value(QStringLiteral("qrcode_url")).toString();
        m_intervalSec = o.value(QStringLiteral("interval")).toInt(3);
        if (m_intervalSec <= 0)
            m_intervalSec = 3;
        const int expiresIn = o.value(QStringLiteral("expires_in")).toInt(300);
        m_expiresAt = QDateTime::currentMSecsSinceEpoch() + qint64(expiresIn) * 1000;

        if (m_deviceCode.isEmpty()) {
            const QString err = o.value(QStringLiteral("error")).toString();
            const QString desc = o.value(QStringLiteral("error_description")).toString();
            emit failed(err.isEmpty()
                            ? TRq("Baidu did not return a QR code.")
                            : TRq("Baidu refused the QR request: %1 %2").arg(err, desc));
            return;
        }

        if (m_verificationUrl.isEmpty())
            m_verificationUrl = QStringLiteral("https://openapi.baidu.com/device");

        emit statusChanged(qrUrl.isEmpty()
                               ? TRq("Open %1 and enter code %2")
                                     .arg(m_verificationUrl, m_userCode)
                               : TRq("Scan the QR code with the Baidu app..."));

        if (!qrUrl.isEmpty())
            fetchQrImage(QUrl(qrUrl));
        else
            emit qrCodeReady(QImage(), m_verificationUrl, m_userCode);

        schedulePoll();
    });
}

// ---------------------------------------------------------------------------
// Step 2: the QR image itself (served as a PNG by Baidu)
// ---------------------------------------------------------------------------
void BaiduQrLogin::fetchQrImage(const QUrl &url)
{
    QNetworkRequest req(url);
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                     QNetworkRequest::NoLessSafeRedirectPolicy);
    QNetworkReply *reply = m_net->get(req);
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        reply->deleteLater();
        const QByteArray data = reply->readAll();
        QImage image;
        if (reply->error() == QNetworkReply::NoError)
            image = QImage::fromData(data);
        emit qrCodeReady(image, m_verificationUrl, m_userCode);
    });
}

// ---------------------------------------------------------------------------
// Step 3: poll for the approval
// ---------------------------------------------------------------------------
void BaiduQrLogin::schedulePoll()
{
    m_pollTimer->start(qMax(2, m_intervalSec) * 1000);
}

void BaiduQrLogin::pollToken()
{
    if (m_deviceCode.isEmpty())
        return;
    if (m_expiresAt > 0 && QDateTime::currentMSecsSinceEpoch() > m_expiresAt) {
        cancel();
        emit failed(TRq("The QR code expired. Click Refresh to get a new one."));
        return;
    }

    QUrl url(QString::fromLatin1(kTokenEndpoint));
    QUrlQuery q;
    q.addQueryItem(QStringLiteral("grant_type"), QStringLiteral("device_token"));
    q.addQueryItem(QStringLiteral("code"), m_deviceCode);
    q.addQueryItem(QStringLiteral("client_id"), m_clientId);
    q.addQueryItem(QStringLiteral("client_secret"), m_clientSecret);
    url.setQuery(q);

    QNetworkRequest req(url);
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                     QNetworkRequest::NoLessSafeRedirectPolicy);
    QNetworkReply *reply = m_net->get(req);
    m_pending = reply;
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        reply->deleteLater();
        if (m_pending == reply)
            m_pending = nullptr;

        const QByteArray body = reply->readAll();
        const QJsonObject o = QJsonDocument::fromJson(body).object();
        const QString error = o.value(QStringLiteral("error")).toString();

        if (error.isEmpty()) {
            const QString token = o.value(QStringLiteral("access_token")).toString();
            if (!token.isEmpty()) {
                const QString refresh = o.value(QStringLiteral("refresh_token")).toString();
                const int expiresIn = o.value(QStringLiteral("expires_in")).toInt(0);
                cancel();
                emit statusChanged(TRq("Authorised. Click OK to connect."));
                emit finished(token, refresh, expiresIn);
                return;
            }
        }

        if (error == QLatin1String("authorization_pending")) {
            emit statusChanged(TRq("Waiting for the scan to be approved..."));
            schedulePoll();
            return;
        }
        if (error == QLatin1String("expired_token")) {
            cancel();
            emit failed(TRq("The QR code expired. Click Refresh to get a new one."));
            return;
        }
        if (error == QLatin1String("authorization_declined")) {
            cancel();
            emit failed(TRq("Authorisation was declined on the phone."));
            return;
        }
        if (error.isEmpty() && reply->error() != QNetworkReply::NoError) {
            emit statusChanged(TRq("Network hiccup (%1), retrying...")
                                   .arg(reply->errorString()));
            schedulePoll();
            return;
        }

        cancel();
        emit failed(TRq("Baidu login failed: %1 %2")
                        .arg(error, o.value(QStringLiteral("error_description")).toString()));
    });
}

#ifndef BAIDUQRLOGIN_H
#define BAIDUQRLOGIN_H

#include <QObject>
#include <QImage>
#include <QString>
#include <QUrl>

class QNetworkAccessManager;
class QNetworkReply;
class QTimer;

// ---------------------------------------------------------------------------
// Baidu Pan QR-code ("scan to log in") authorisation.
//
// Uses Baidu's OAuth 2.0 device-code flow, which is what the official QR login
// is built on:
//   1. GET /oauth/2.0/qrcode      -> device_code, user_code, qrcode_url
//   2. show the qrcode_url image  -> the phone app scans it and authorises
//   3. poll /oauth/2.0/token      -> the access_token is issued once approved
//
// Unlike the old "paste an access_token" flow the user never has to copy a
// token: the dialog just displays the QR code and waits.
// ---------------------------------------------------------------------------
class BaiduQrLogin : public QObject
{
    Q_OBJECT
public:
    explicit BaiduQrLogin(QObject *parent = nullptr);

    // Ask Baidu for a fresh device/QR code and start polling for approval.
    void start(const QString &clientId, const QString &clientSecret);
    void cancel();
    bool isRunning() const { return !m_deviceCode.isEmpty(); }

signals:
    // QR image ready (may be a null image when only the URL could be fetched).
    void qrCodeReady(const QImage &image, const QString &verificationUrl,
                     const QString &userCode);
    // Human readable progress, suitable for a status label.
    void statusChanged(const QString &text);
    void finished(const QString &accessToken, const QString &refreshToken,
                  int expiresIn);
    void failed(const QString &reason);

private:
    void requestQrCode();
    void fetchQrImage(const QUrl &url);
    void schedulePoll();
    void pollToken();
    void stop();

    QNetworkAccessManager *m_net = nullptr;
    QTimer *m_pollTimer = nullptr;

    QString m_clientId;
    QString m_clientSecret;
    QString m_deviceCode;
    QString m_userCode;
    QString m_verificationUrl;
    qint64 m_expiresAt = 0;      // ms since epoch
    int m_intervalSec = 3;
    QNetworkReply *m_pending = nullptr;
};

#endif // BAIDUQRLOGIN_H

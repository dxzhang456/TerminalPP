#ifndef SERIALSESSION_H
#define SERIALSESSION_H

#include <QObject>
#include <QStringList>

#include "serialtypes.h"

#ifdef Q_OS_ANDROID
class AndroidUsbSerialPort;
#else
#include <QSerialPort>
#endif

// Serial/UART configuration, replicating PuTTY's serial options.
struct SerialConfig {
    QString portName;                                   // e.g. COM3 / /dev/ttyUSB0
    qint32  baudRate = 115200;
    TpSerial::DataBits dataBits = TpSerial::Data8;
    TpSerial::Parity   parity   = TpSerial::NoParity;
    TpSerial::StopBits stopBits = TpSerial::OneStop;
    TpSerial::FlowControl flow  = TpSerial::NoFlowControl;
    bool localEcho = false;
    QString lineEnding = "CR";                          // CR, LF, CRLF, None
};

// Wraps QSerialPort for the PuTTY-like UART terminal.
//
// On Android there is no QtSerialPort backend, so the same class is backed by
// the USB-Host implementation in src/android/androidusbserial.* (CDC-ACM,
// FTDI, CH340/CH341, CP210x). The public API is identical on both platforms.
class SerialSession : public QObject
{
    Q_OBJECT
public:
    explicit SerialSession(QObject *parent = nullptr);
    ~SerialSession() override;

    void setConfig(const SerialConfig &cfg) { m_config = cfg; }
    const SerialConfig &config() const { return m_config; }

    bool open();
    void close();
    bool isOpen() const;

    static QStringList availablePorts();

public slots:
    void sendData(const QByteArray &data);

signals:
    void dataReceived(const QByteArray &data);
    void opened();
    void closed();
    void errorText(const QString &text);

private slots:
#ifdef Q_OS_ANDROID
    void onAndroidData(const QByteArray &data);
    void onAndroidError(const QString &text);
    void onAndroidClosed();
#else
    void onReadyRead();
    void onError(QSerialPort::SerialPortError err);
#endif

private:
    SerialConfig m_config;
#ifdef Q_OS_ANDROID
    AndroidUsbSerialPort *m_port = nullptr;
#else
    QSerialPort *m_port = nullptr;
#endif
};

#endif // SERIALSESSION_H

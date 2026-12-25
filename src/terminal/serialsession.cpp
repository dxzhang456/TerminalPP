#include "serialsession.h"

#ifdef Q_OS_ANDROID
#  include "android/androidusbserial.h"
#else
#  include <QSerialPortInfo>
#endif

SerialSession::SerialSession(QObject *parent)
    : QObject(parent)
{
#ifdef Q_OS_ANDROID
    m_port = new AndroidUsbSerialPort(this);
    connect(m_port, &AndroidUsbSerialPort::dataReceived,
            this, &SerialSession::onAndroidData);
    connect(m_port, &AndroidUsbSerialPort::errorText,
            this, &SerialSession::onAndroidError);
    connect(m_port, &AndroidUsbSerialPort::closed,
            this, &SerialSession::onAndroidClosed);
#else
    m_port = new QSerialPort(this);
    connect(m_port, &QSerialPort::readyRead, this, &SerialSession::onReadyRead);
    connect(m_port, &QSerialPort::errorOccurred, this, &SerialSession::onError);
#endif
}

SerialSession::~SerialSession()
{
    close();
}

QStringList SerialSession::availablePorts()
{
#ifdef Q_OS_ANDROID
    return AndroidUsbSerialPort::availablePorts();
#else
    QStringList ports;
    const auto infos = QSerialPortInfo::availablePorts();
    for (const QSerialPortInfo &info : infos)
        ports << info.portName();
    return ports;
#endif
}

bool SerialSession::isOpen() const
{
    return m_port && m_port->isOpen();
}

bool SerialSession::open()
{
    if (isOpen())
        close();

#ifdef Q_OS_ANDROID
    // Devices plugged in after the dialog was populated are only usable once
    // the user has granted the per-device USB permission; requesting it here
    // makes the next Open attempt succeed transparently.
    AndroidUsbSerialPort::requestPermission(m_config.portName);
    if (!m_port->open(m_config.portName, m_config.baudRate,
                      int(m_config.dataBits), int(m_config.parity),
                      int(m_config.stopBits), int(m_config.flow))) {
        emit errorText(tr("\r\n[Failed to open %1]\r\n").arg(m_config.portName));
        return false;
    }
#else
    m_port->setPortName(m_config.portName);
    m_port->setBaudRate(m_config.baudRate);
    m_port->setDataBits(static_cast<QSerialPort::DataBits>(m_config.dataBits));
    m_port->setParity(static_cast<QSerialPort::Parity>(m_config.parity));
    m_port->setStopBits(static_cast<QSerialPort::StopBits>(m_config.stopBits));
    m_port->setFlowControl(static_cast<QSerialPort::FlowControl>(m_config.flow));

    if (!m_port->open(QIODevice::ReadWrite)) {
        emit errorText(tr("\r\n[Failed to open %1: %2]\r\n")
                           .arg(m_config.portName, m_port->errorString()));
        return false;
    }
#endif

    const QString parityStr = (m_config.parity == TpSerial::NoParity)   ? "N" :
                              (m_config.parity == TpSerial::EvenParity)  ? "E" :
                              (m_config.parity == TpSerial::OddParity)   ? "O" :
                              (m_config.parity == TpSerial::MarkParity)  ? "M" : "S";
    const QString stopStr = (m_config.stopBits == TpSerial::OneStop) ? "1" :
                            (m_config.stopBits == TpSerial::TwoStop) ? "2" : "1.5";
    emit errorText(tr("\r\n[Opened %1 @ %2 baud %3%4%5]\r\n")
                       .arg(m_config.portName)
                       .arg(m_config.baudRate)
                       .arg(static_cast<int>(m_config.dataBits))
                       .arg(parityStr)
                       .arg(stopStr));
    emit opened();
    return true;
}

void SerialSession::close()
{
#ifdef Q_OS_ANDROID
    if (m_port && m_port->isOpen()) {
        m_port->close();
        emit closed();
    }
#else
    if (m_port && m_port->isOpen()) {
        m_port->close();
        emit closed();
    }
#endif
}

void SerialSession::sendData(const QByteArray &data)
{
    if (!isOpen())
        return;

    QByteArray out = data;

    // Translate Enter (\r from terminal widget) into the configured line ending.
    if (out == "\r") {
        if (m_config.lineEnding == "LF")
            out = "\n";
        else if (m_config.lineEnding == "CRLF")
            out = "\r\n";
        else if (m_config.lineEnding == "None")
            out = "";
        else
            out = "\r";
    }

    m_port->write(out);

    // Local echo (PuTTY option).
    if (m_config.localEcho && !out.isEmpty())
        emit dataReceived(out == "\r\n" ? QByteArray("\r\n") : out);
}

#ifdef Q_OS_ANDROID

void SerialSession::onAndroidData(const QByteArray &data)
{
    emit dataReceived(data);
}

void SerialSession::onAndroidError(const QString &text)
{
    emit errorText(QStringLiteral("\r\n[%1]\r\n").arg(text));
}

void SerialSession::onAndroidClosed()
{
    emit errorText(tr("\r\n[Serial device removed or disconnected]\r\n"));
    emit closed();
}

#else

void SerialSession::onReadyRead()
{
    QByteArray data = m_port->readAll();
    if (!data.isEmpty())
        emit dataReceived(data);
}

void SerialSession::onError(QSerialPort::SerialPortError err)
{
    if (err == QSerialPort::NoError)
        return;
    if (err == QSerialPort::ResourceError) {
        emit errorText(tr("\r\n[Serial device removed or disconnected]\r\n"));
        close();
    }
}

#endif

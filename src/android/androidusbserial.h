#ifndef ANDROIDUSBSERIAL_H
#define ANDROIDUSBSERIAL_H

#include <QObject>
#include <QByteArray>
#include <QString>
#include <QStringList>

// ---------------------------------------------------------------------------
// Android USB-Host serial port.
//
// Qt has no QtSerialPort backend on Android, so this class implements the same
// role natively on top of android.hardware.usb: the actual USB/ACM protocol
// handling lives in Java (android/common/src/org/terminalpp/UsbSerialBridge.java,
// supporting CDC-ACM, FTDI, CH340/CH341 and CP210x chips) while this QObject
// adapts it to the Qt signal/slot world SerialSession already speaks.
//
// Port names are reported as "<chip>:<deviceId>" (e.g. "cdc:1002") so that the
// existing SerialConfig::portName field can carry them unchanged, including
// through the saved-session store.
// ---------------------------------------------------------------------------
class AndroidUsbSerialPort : public QObject
{
    Q_OBJECT
public:
    explicit AndroidUsbSerialPort(QObject *parent = nullptr);
    ~AndroidUsbSerialPort() override;

    bool open(const QString &portName, qint32 baudRate, int dataBits,
              int parity, int stopBits, int flow);
    void close();
    bool isOpen() const { return m_open; }

    qint64 write(const QByteArray &data);

    // "<chip>:<deviceId>" for every attached USB serial adapter.
    static QStringList availablePorts();

    // Kick an OS permission request for the given port (result is delivered
    // asynchronously; the UI simply re-opens or lists ports again).
    static void requestPermission(const QString &portName);

    // Called from the JNI entry points in the .cpp file.
    void handleData(const QByteArray &data);
    void handleError(const QString &text);
    void handleClosed();

signals:
    void dataReceived(const QByteArray &data);
    void errorText(const QString &text);
    void closed();

private:
    bool m_open = false;
    int m_handleId = -1;   // id handed to the Java layer
};

#endif // ANDROIDUSBSERIAL_H
